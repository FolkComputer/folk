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

#define ATOMICALLY_MAX_LOOKAHEAD 2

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

static bool genRcAcquire(_Atomic GenRc* genRcPtr, int32_t gen) {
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
static bool genRcRelease(_Atomic GenRc* genRcPtr) {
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
static void genRcMarkAsDead(_Atomic GenRc* genRcPtr) {
    // ASSUMES that rc > 0 (because the caller must have acquired the
    // rc before calling us), which means gen cannot change. We do the
    // loop here in case the rc changes.
    GenRc oldGenRc;
    GenRc newGenRc;
    do {
        oldGenRc = *genRcPtr;
        newGenRc = oldGenRc;

        newGenRc.alive = false;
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

static void destructorSetInit(DestructorSet* set) {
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
static void destructorSetAdd(DestructorSet* set, Destructor* d) {
    destructorSetAddImpl(set, d);
}

static void destructorSetInherit(DestructorSet* to, DestructorSet* from) {
    for (int i = 0; i < from->destructorsCount; i++) {
        destructorSetAddImpl(to, from->destructors[i]);
    }
}

static void destructorSetReleaseAll(DestructorSet* set) {
    for (int i = 0; i < set->destructorsCount; i++) {
        if (set->destructors[i] != NULL) {
            destructorRelease(set->destructors[i]);
        }
        set->destructors[i] = NULL;
    }
    free(set->destructors);
    set->destructors = NULL;
}

// Each supporting Claim/Wish/Say/Assert/Hold or pinned propagation for a
// Statement has a StatementDetails entry. Guarded by Statement.detailsMutex.
typedef struct StatementDetails {
    MatchRef parentMatch;
    struct VersionMap* versionMap; // Owned ref (NULL = unversioned/empty).
    long keepMs;
    DestructorSet destructorSet;
    char sourceFileName[100];
    int sourceLineNumber;
} StatementDetails;

// Statement datatype. There is only one Statement per clause, but multiple
// different Claim/Wish/Says can support the same Statement. Each one of
// these will have a different `details` entry.

typedef struct Statement {
    _Atomic GenRc genRc;

    // Immutable statement properties:
    // -----

    // Owned by the DB. clause cannot be mutated or invalidated while
    // rc > 0.
    Clause* _Atomic clause;

    // Cached from initial creation for lock-free debugging/stack traces.
    char sourceFileName[100];
    int sourceLineNumber;

    // Mutable statement properties:
    // -----

    // Mirrors detailsLen (how many living supports this statement has).
    // A kept statement may have parentCount == 0 while keepRemovalPending is true.
    _Atomic int parentCount;

    // How many RUN_WHEN work items triggered by this statement are
    // currently waiting in work queues (incremented on enqueue,
    // decremented on dequeue or discard).
    _Atomic int queuedReactions;

    // A list containing the metadata of each instance of a statement
    // supporting this clause.
    StatementDetails* details;
    int detailsLen;
    int detailsCap;
    pthread_mutex_t detailsMutex;

    // These fields form one lifecycle state and must only be read or
    // written while lifecycleMutex is held. keepGeneration invalidates
    // timers that were scheduled before a statement was revived.
    bool keepRemovalPending;
    uint64_t keepGeneration;
    bool removing;
    // Retained VersionMap of the last kept detail while keepRemovalPending is
    // true (guarded by detailsMutex). Allows atomic queries to keep seeing a
    // kept statement during its grace window and lets ReapVersion reap it
    // immediately if a newer version converges first.
    struct VersionMap* keepVersionMap;
    pthread_mutex_t lifecycleMutex;

    // ListOfEdgeTo MatchRef. Used for removal and live-match lookup.
    ListOfEdgeTo* childMatches;
    pthread_mutex_t childMatchesMutex;
} Statement;

// Match datatype:

typedef struct MatchChild {
    StatementRef ref;
    bool isAtomic;
} MatchChild;

// Transient state that only exists while a Match's Tcl body is running.
// Allocated in matchNew; stolen and freed in dbFinishMatch (or matchDestroy
// on early abort).
typedef struct MatchExec {
    int workerThreadIndex;
    struct VersionMap* bodyVmap;      // Present-step VersionMap for body Claims (retained).
    AtomicallyVersion** heldInflight; // stb_ds array: inflight versions discharged in dbFinishMatch.
    struct VersionMap** pendingPins;  // stb_ds array: pins queued while body is running.
} MatchExec;

enum {
    MATCH_SLOT_FREE = 0,
    MATCH_SLOT_LIVE = 1,
    MATCH_SLOT_REMOVING = 2,
};

typedef struct Match {
    _Atomic GenRc genRc;

    // Lifecycle state: MATCH_SLOT_FREE / LIVE / REMOVING.
    // Release-stored to MATCH_SLOT_FREE at the end of matchDestroy (paired
    // with acquire load in matchNew).
    _Atomic uint8_t slotState;

    // Set to true once the Tcl evaluation that builds the match completes.
    // As long as isCompleted is false, workerThread is subject to termination
    // signal (SIGUSR1) if the match is removed.
    _Atomic bool isCompleted;

    // Immutable match properties:
    WhenKind whenKind;
    StatementRef parents[2];
    int nParents;

    DestructorSet destructorSet;
    pthread_mutex_t destructorSetMutex;

    // All fields below are guarded by childStatementsMutex:
    MatchExec* exec;              // Non-NULL only while body is running.
    MatchChild* children;         // stb_ds array of emitted child statements.
    struct VersionMap** vmaps;    // stb_ds array of active pinning VersionMaps.
    Atomically** ownedSequences;  // stb_ds array of sequences owned via scoped -init.

    pthread_mutex_t childStatementsMutex;
} Match;

// Database datatypes:

typedef struct AtomicallyVersion {
    int version;

    // Used to find older version to reap and check latestConvergedNumber.
    struct Atomically* atomically;

    // When this is >0, there are still operations in flight within
    // this AtomicallyVersion arena. When this is 0, this
    // AtomicallyVersion is 'fully converged' once prior versions have
    // converged and it has claims. Never negative.
    int _Atomic inflightCount;

    // Protected by atomically->mutex:
    bool isInit;
    bool isNext;
    bool hasConverged;
    bool reaped;

    // Statements and Matches that reference this version. Protected by
    // atomically->mutex until `reaped` becomes true.
    ListOfEdgeTo* statements;
    ListOfEdgeTo* matches;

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

    pthread_mutex_t mutex;

    int _Atomic nextVersion;
    int _Atomic latestConvergedNumber;

    // Protected by mutex:
    MatchRef ownerMatch;       // MATCH_REF_NULL if detached / unowned
    int lastInitVersion;       // highest version allocated by -init or tombstone (-1 initially)
    AtomicallyVersionList* allVersions;
} Atomically;

static void atomicallyVersionRetain(AtomicallyVersion* v) {
    int prev = atomic_fetch_add(&v->rc, 1);
    assert(prev > 0);
}
static void atomicallyVersionRelease(AtomicallyVersion* v) {
    int prev = atomic_fetch_sub(&v->rc, 1);
    assert(prev > 0);
    if (prev == 1) {
        free(v->statements);
        free(v->matches);
        free(v);
    }
}

// This represents the current atomic versions for each key involved.
// Entries are distinct by Atomically* and ordered from outermost to innermost
// (entries[nEntries - 1] is the innermost key).
typedef struct VersionMap {
    int _Atomic refcount;
    int nEntries;
    AtomicallyVersion* entries[];
} VersionMap;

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
    DbOnConvergedFn onConverged;
    DbOnLookaheadWakeFn onLookaheadWake;

    // One for each `atomically` sequence key.
    Atomically atomicallys[1024];
    // Guards the array slots (not individual Atomically structs).
    Mutex atomicallysMutex;
} Db;

////////////////////////////////////////////////////////////
// Forward declarations:
////////////////////////////////////////////////////////////

static void dbTryConverge(Db* db, Atomically* atomically);
static void dbReapVersion(Db* db, AtomicallyVersion* oldVer);
static void dbReleaseSequenceOwner(Db* db, Atomically* atomically, MatchRef dyingOwner);
static void dbAtomicallyVersionInflightIncr(AtomicallyVersion* v);
static void dbAtomicallyVersionInflightDecr(Db* db, AtomicallyVersion* v);
static bool dbRegisterStatementForVersionMap(Db* db, StatementRef ref, VersionMap* vmap);
static bool dbRegisterMatchForVersionMap(Db* db, MatchRef ref, VersionMap* vmap);
static void matchPropagatePin(Db* db, Match* match, VersionMap* pinVmap,
                              StatementRef* childRefs, int nChildRefs);
static void statementRemoveDetailsForParent(Db* db, Statement* stmt, MatchRef parentMatch);
static void statementRemoveDetailsForVersion(Db* db, Statement* stmt, AtomicallyVersion* oldVer);

////////////////////////////////////////////////////////////
// EdgeTo and ListOfEdgeTo:
////////////////////////////////////////////////////////////

static ListOfEdgeTo* listOfEdgeToNew(size_t capacityEdges) {
    ListOfEdgeTo* ret = calloc(SIZEOF_LIST_OF_EDGE_TO(capacityEdges), 1);
    ret->capacityEdges = capacityEdges;
    ret->nEdges = 0;
    return ret;
}
static void listOfEdgeToDefragment(ListEdgeCheckerFn checker, void* checkerArg,
                                   ListOfEdgeTo** listPtr);
static void listOfEdgeToAdd(ListEdgeCheckerFn checker, void* checkerArg,
                            ListOfEdgeTo** listPtr, uint64_t to) {
    if ((*listPtr)->nEdges == (*listPtr)->capacityEdges) {
        if (checker != NULL) {
            listOfEdgeToDefragment(checker, checkerArg, listPtr);
        }
        if ((*listPtr)->nEdges == (*listPtr)->capacityEdges) {
            (*listPtr)->capacityEdges = (*listPtr)->capacityEdges * 2;
            *listPtr = realloc(*listPtr, SIZEOF_LIST_OF_EDGE_TO((*listPtr)->capacityEdges));
        }
    }

    assert((*listPtr)->nEdges < (*listPtr)->capacityEdges);
    (*listPtr)->edges[(*listPtr)->nEdges++] = to;
}
static bool listOfEdgeToContains(const ListOfEdgeTo* list, uint64_t to) {
    if (list == NULL) { return false; }
    for (size_t i = 0; i < list->nEdges; i++) {
        if (list->edges[i] == to) { return true; }
    }
    return false;
}

static void listOfEdgeToDefragment(ListEdgeCheckerFn checker, void* checkerArg,
                                   ListOfEdgeTo** listPtr) {
    ListOfEdgeTo* list = calloc(SIZEOF_LIST_OF_EDGE_TO((*listPtr)->capacityEdges), 1);
    size_t nEdges = 0;
    for (size_t i = 0; i < (*listPtr)->nEdges; i++) {
        uint64_t edge = (*listPtr)->edges[i];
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
// VersionMap:
////////////////////////////////////////////////////////////

static VersionMap* versionMapNew(int nEntries, AtomicallyVersion* const* entries) {
    if (nEntries == 0) { return NULL; }
    VersionMap* map = malloc(sizeof(VersionMap) + sizeof(AtomicallyVersion*) * nEntries);
    atomic_init(&map->refcount, 1);
    map->nEntries = nEntries;
    for (int i = 0; i < nEntries; i++) {
        map->entries[i] = entries[i];
        atomicallyVersionRetain(entries[i]);
    }
    return map;
}

VersionMap* versionMapSingleton(AtomicallyVersion* v) {
    if (v == NULL) { return NULL; }
    return versionMapNew(1, &v);
}

VersionMap* versionMapRef(VersionMap* map) {
    if (map == NULL) { return NULL; }
    int prev = atomic_fetch_add_explicit(&map->refcount, 1, memory_order_relaxed);
    assert(prev > 0);
    return map;
}

void versionMapDropRef(VersionMap* map) {
    if (map == NULL) { return; }
    int prev = atomic_fetch_sub_explicit(&map->refcount, 1, memory_order_release);
    assert(prev > 0);
    if (prev == 1) {
        atomic_thread_fence(memory_order_acquire);
        for (int i = 0; i < map->nEntries; i++) {
            atomicallyVersionRelease(map->entries[i]);
        }
        free(map);
    }
}

bool versionMapEqual(const VersionMap* a, const VersionMap* b) {
    if (a == b) { return true; }
    int nA = a == NULL ? 0 : a->nEntries;
    int nB = b == NULL ? 0 : b->nEntries;
    if (nA != nB) { return false; }
    for (int i = 0; i < nA; i++) {
        bool found = false;
        for (int j = 0; j < nB; j++) {
            if (a->entries[i] == b->entries[j]) {
                found = true;
                break;
            }
        }
        if (!found) { return false; }
    }
    return true;
}

bool versionMapCompatible(const VersionMap* a, const VersionMap* b) {
    if (a == NULL || b == NULL) { return true; }
    for (int i = 0; i < a->nEntries; i++) {
        for (int j = 0; j < b->nEntries; j++) {
            if (a->entries[i]->atomically == b->entries[j]->atomically &&
                a->entries[i] != b->entries[j]) {
                return false;
            }
        }
    }
    return true;
}

VersionMap* versionMapMerge(const VersionMap* a, const VersionMap* b) {
    if (a == NULL && b == NULL) { return NULL; }
    if (a == NULL) { return versionMapRef((VersionMap*)b); }
    if (b == NULL) { return versionMapRef((VersionMap*)a); }

    int maxEntries = a->nEntries + b->nEntries;
    AtomicallyVersion* merged[maxEntries];
    int n = 0;
    for (int i = 0; i < a->nEntries; i++) {
        merged[n++] = a->entries[i];
    }
    for (int j = 0; j < b->nEntries; j++) {
        bool exists = false;
        for (int i = 0; i < a->nEntries; i++) {
            if (a->entries[i]->atomically == b->entries[j]->atomically) {
                assert(a->entries[i] == b->entries[j]);
                exists = true;
                break;
            }
        }
        if (!exists) {
            merged[n++] = b->entries[j];
        }
    }
    return versionMapNew(n, merged);
}

bool versionMapIsCurrent(const VersionMap* map) {
    if (map == NULL) { return true; }
    for (int i = 0; i < map->nEntries; i++) {
        AtomicallyVersion* v = map->entries[i];
        if (v->version != atomic_load(&v->atomically->latestConvergedNumber)) {
            return false;
        }
    }
    return true;
}

bool versionMapNotSuperseded(const VersionMap* map) {
    if (map == NULL) { return true; }
    for (int i = 0; i < map->nEntries; i++) {
        AtomicallyVersion* v = map->entries[i];
        if (v->version < atomic_load(&v->atomically->latestConvergedNumber)) {
            return false;
        }
    }
    return true;
}

bool versionMapWithinLookahead(const VersionMap* map) {
    if (map == NULL) { return true; }
    for (int i = 0; i < map->nEntries; i++) {
        AtomicallyVersion* v = map->entries[i];
        if (v->version > atomic_load(&v->atomically->latestConvergedNumber) + ATOMICALLY_MAX_LOOKAHEAD) {
            return false;
        }
    }
    return true;
}

bool versionMapContains(const VersionMap* map, const AtomicallyVersion* v) {
    if (map == NULL || v == NULL) { return false; }
    for (int i = 0; i < map->nEntries; i++) {
        if (map->entries[i] == v) { return true; }
    }
    return false;
}
static bool versionMapContainsVersion(const VersionMap* map, const AtomicallyVersion* v) {
    return versionMapContains(map, v);
}

AtomicallyVersion* versionMapInnermost(const VersionMap* map) {
    if (map == NULL || map->nEntries == 0) { return NULL; }
    return map->entries[map->nEntries - 1];
}

AtomicallyVersion* versionMapFindAtomically(const VersionMap* map, const Atomically* a) {
    if (map == NULL || a == NULL) { return NULL; }
    for (int i = 0; i < map->nEntries; i++) {
        if (map->entries[i]->atomically == a) {
            return map->entries[i];
        }
    }
    return NULL;
}

void versionMapInflightIncr(VersionMap* map) {
    if (map == NULL) { return; }
    for (int i = 0; i < map->nEntries; i++) {
        dbAtomicallyVersionInflightIncr(map->entries[i]);
    }
}

void versionMapInflightDecr(Db* db, VersionMap* map) {
    if (map == NULL) { return; }
    for (int i = 0; i < map->nEntries; i++) {
        dbAtomicallyVersionInflightDecr(db, map->entries[i]);
    }
}

////////////////////////////////////////////////////////////
// Atomically helpers (internal):
////////////////////////////////////////////////////////////

static AtomicallyVersion* atomicallyFindVersionLocked(Atomically* atomically, int version) {
    AtomicallyVersionList* node = atomically->allVersions;
    while (node != NULL) {
        if (node->version->version == version) {
            return node->version;
        }
        node = node->next;
    }
    return NULL;
}

static AtomicallyVersion* atomicallyGetOrCreateVersionLocked(Atomically* atomically, int version) {
    AtomicallyVersion* existing = atomicallyFindVersionLocked(atomically, version);
    if (existing != NULL) {
        return existing;
    }

    AtomicallyVersion* v = calloc(1, sizeof(AtomicallyVersion));
    v->version = version;
    v->atomically = atomically;
    atomic_init(&v->inflightCount, 0);
    v->isInit = false;
    v->isNext = false;
    v->hasConverged = false;
    v->reaped = false;
    v->statements = listOfEdgeToNew(8);
    v->matches = listOfEdgeToNew(8);
    // 1 ref owned by atomically->allVersions.
    atomic_init(&v->rc, 1);

    AtomicallyVersionList* node = malloc(sizeof(AtomicallyVersionList));
    node->version = v;
    node->next = atomically->allVersions;
    atomically->allVersions = node;
    return v;
}

VersionMap* versionMapNextVersions(Db* db, const VersionMap* map) {
    (void)db;
    if (map == NULL || map->nEntries == 0) { return NULL; }
    AtomicallyVersion* nexts[map->nEntries];
    for (int i = 0; i < map->nEntries; i++) {
        Atomically* a = map->entries[i]->atomically;
        int nextVer = map->entries[i]->version + 1;
        pthread_mutex_lock(&a->mutex);
        AtomicallyVersion* nv = atomicallyGetOrCreateVersionLocked(a, nextVer);
        atomicallyVersionRetain(nv);
        pthread_mutex_unlock(&a->mutex);
        nexts[i] = nv;
    }
    VersionMap* ret = versionMapNew(map->nEntries, nexts);
    for (int i = 0; i < map->nEntries; i++) {
        atomicallyVersionRelease(nexts[i]);
    }
    return ret;
}

static bool statementChecker(void* db, uint64_t ref) {
    return statementCheck((Db*) db, (StatementRef) { .val = ref });
}
static bool matchChecker(void* db, uint64_t ref) {
    return matchCheck((Db*) db, (MatchRef) { .val = ref });
}

static bool dbRegisterStatementForVersionMap(Db* db, StatementRef ref, VersionMap* vmap) {
    if (vmap == NULL) { return true; }
    for (int i = 0; i < vmap->nEntries; i++) {
        AtomicallyVersion* v = vmap->entries[i];
        Atomically* a = v->atomically;
        pthread_mutex_lock(&a->mutex);
        if (v->reaped) {
            pthread_mutex_unlock(&a->mutex);
            return false;
        }
        if (!listOfEdgeToContains(v->statements, ref.val)) {
            listOfEdgeToAdd(statementChecker, db, &v->statements, ref.val);
        }
        pthread_mutex_unlock(&a->mutex);
    }
    return true;
}

static bool dbRegisterMatchForVersionMap(Db* db, MatchRef ref, VersionMap* vmap) {
    if (vmap == NULL) { return true; }
    for (int i = 0; i < vmap->nEntries; i++) {
        AtomicallyVersion* v = vmap->entries[i];
        Atomically* a = v->atomically;
        pthread_mutex_lock(&a->mutex);
        if (v->reaped) {
            pthread_mutex_unlock(&a->mutex);
            return false;
        }
        if (!listOfEdgeToContains(v->matches, ref.val)) {
            listOfEdgeToAdd(matchChecker, db, &v->matches, ref.val);
        }
        pthread_mutex_unlock(&a->mutex);
    }
    return true;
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
    (void)db;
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

static void statementDetailInit(StatementDetails* d,
                                MatchRef parentMatch,
                                VersionMap* vmap,
                                long keepMs,
                                const char* sourceFileName,
                                int sourceLineNumber,
                                Destructor* destructor,
                                Match* parentMatchPtr,
                                Match* inheritDestructorsFromMatch) {
    d->parentMatch = parentMatch;
    d->versionMap = versionMapRef(vmap);
    d->keepMs = keepMs;
    destructorSetInit(&d->destructorSet);
    if (destructor != NULL) {
        destructorSetAdd(&d->destructorSet, destructor);
    }
    if (parentMatchPtr != NULL) {
        pthread_mutex_lock(&parentMatchPtr->destructorSetMutex);
        destructorSetInherit(&d->destructorSet, &parentMatchPtr->destructorSet);
        pthread_mutex_unlock(&parentMatchPtr->destructorSetMutex);
    }
    if (inheritDestructorsFromMatch != NULL && inheritDestructorsFromMatch != parentMatchPtr) {
        pthread_mutex_lock(&inheritDestructorsFromMatch->destructorSetMutex);
        destructorSetInherit(&d->destructorSet, &inheritDestructorsFromMatch->destructorSet);
        pthread_mutex_unlock(&inheritDestructorsFromMatch->destructorSetMutex);
    }
    snprintf(d->sourceFileName, sizeof(d->sourceFileName),
             "%s", sourceFileName != NULL ? sourceFileName : "<unknown>");
    d->sourceLineNumber = sourceLineNumber;
}

static void statementDetailDestroy(StatementDetails* d) {
    destructorSetReleaseAll(&d->destructorSet);
    versionMapDropRef(d->versionMap);
    d->versionMap = NULL;
}

// Creates a new statement with its initial StatementDetails entry.
// Transfers ownership of `clause` to the DB.
static StatementRef statementNew(Db* db, Clause* clause,
                                 long keepMs, VersionMap* vmap,
                                 const char* sourceFileName,
                                 int sourceLineNumber,
                                 MatchRef parentMatch,
                                 Destructor* destructor,
                                 Match* parentMatchPtr,
                                 Match* inheritDestructorsFromMatch) {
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

    // We now have exclusive access to stmt.
    atomic_store(&stmt->clause, clause);
    snprintf(stmt->sourceFileName, sizeof(stmt->sourceFileName),
             "%s", sourceFileName != NULL ? sourceFileName : "<unknown>");
    stmt->sourceLineNumber = sourceLineNumber;

    stmt->detailsCap = 4;
    stmt->detailsLen = 1;
    stmt->details = malloc(sizeof(StatementDetails) * stmt->detailsCap);
    statementDetailInit(&stmt->details[0], parentMatch, vmap, keepMs,
                        sourceFileName, sourceLineNumber,
                        destructor, parentMatchPtr, inheritDestructorsFromMatch);
    pthread_mutex_init(&stmt->detailsMutex, NULL);

    atomic_store(&stmt->parentCount, 1);
    atomic_store(&stmt->queuedReactions, 0);
    stmt->keepRemovalPending = false;
    stmt->keepGeneration = 0;
    stmt->removing = false;
    stmt->keepVersionMap = NULL;
    pthread_mutex_init(&stmt->lifecycleMutex, NULL);

    stmt->childMatches = listOfEdgeToNew(8);

    pthread_mutexattr_t mta;
    pthread_mutexattr_init(&mta);
    pthread_mutexattr_settype(&mta, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&stmt->childMatchesMutex, &mta);
    pthread_mutexattr_destroy(&mta);

    return ret;
}

static void statementDestroy(Statement* stmt) {
    atomic_store(&stmt->parentCount, 0);
    // They should have removed the children first.
    assert(stmt->childMatches == NULL);

    pthread_mutex_lock(&stmt->detailsMutex);
    for (int i = 0; i < stmt->detailsLen; i++) {
        statementDetailDestroy(&stmt->details[i]);
    }
    free(stmt->details);
    stmt->details = NULL;
    stmt->detailsLen = 0;
    stmt->detailsCap = 0;
    versionMapDropRef(stmt->keepVersionMap);
    stmt->keepVersionMap = NULL;
    pthread_mutex_unlock(&stmt->detailsMutex);
    pthread_mutex_destroy(&stmt->detailsMutex);

    pthread_mutex_destroy(&stmt->lifecycleMutex);
    pthread_mutex_destroy(&stmt->childMatchesMutex);

    Clause* stmtClause = statementClause(stmt);
    // Marks this statement slot as being fully free and ready for reuse.
    atomic_store(&stmt->clause, NULL);

    clauseFree(stmtClause);
}

Clause* statementClause(Statement* stmt) { return atomic_load(&stmt->clause); }

bool statementAtomicallyHasConverged(Statement* stmt) {
    bool converged = false;
    pthread_mutex_lock(&stmt->detailsMutex);
    if (stmt->detailsLen > 0) {
        for (int i = 0; i < stmt->detailsLen; i++) {
            if (versionMapIsCurrent(stmt->details[i].versionMap)) {
                converged = true;
                break;
            }
        }
    } else {
        pthread_mutex_lock(&stmt->lifecycleMutex);
        bool keepPending = stmt->keepRemovalPending && !stmt->removing;
        pthread_mutex_unlock(&stmt->lifecycleMutex);
        if (keepPending && versionMapIsCurrent(stmt->keepVersionMap)) {
            converged = true;
        }
    }
    pthread_mutex_unlock(&stmt->detailsMutex);
    return converged;
}

int statementSnapshotVersionMaps(Statement* stmt, VersionMap** outMaps, int maxMaps) {
    int count = 0;
    pthread_mutex_lock(&stmt->detailsMutex);
    for (int i = 0; i < stmt->detailsLen; i++) {
        VersionMap* vm = stmt->details[i].versionMap;
        bool dup = false;
        for (int j = 0; j < count; j++) {
            if (versionMapEqual(outMaps[j], vm)) {
                dup = true;
                break;
            }
        }
        if (!dup && count < maxMaps) {
            outMaps[count++] = versionMapRef(vm);
        }
    }
    pthread_mutex_unlock(&stmt->detailsMutex);
    return count;
}

int statementParentCount(Statement* stmt) {
    return atomic_load(&stmt->parentCount);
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
            if (!atomic_load(&child->isCompleted)) { count++; }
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

// You must call this with childMatchesMutex held.
static void statementAddChildMatch(Db* db, Statement* stmt, MatchRef child) {
    listOfEdgeToAdd(&matchChecker, db,
                    &stmt->childMatches, child.val);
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
        pthread_mutex_lock(&source->detailsMutex);
        for (int j = 0; j < source->detailsLen; j++) {
            destructorSetInherit(snapshot, &source->details[j].destructorSet);
        }
        pthread_mutex_unlock(&source->detailsMutex);
    }
    return destructorNew(releaseBundledDestructors, snapshot);
}

// Helper: appends a new StatementDetails entry to `stmt` unless `stmt` is already
// being removed. Revives a keep-pending statement if needed.
// Sets *outIsNewVmap = true iff `stmt` did not previously have a detail with
// an equal VersionMap.
static bool statementAddDetail(Db* db, Statement* stmt,
                               MatchRef parentMatch, VersionMap* vmap,
                               long keepMs,
                               const char* sourceFileName, int sourceLineNumber,
                               Destructor* destructor,
                               Match* parentMatchPtr,
                               Match* inheritDestructorsFromMatch,
                               bool* outIsNewVmap) {
    if (outIsNewVmap) { *outIsNewVmap = false; }

    pthread_mutex_lock(&stmt->detailsMutex);
    pthread_mutex_lock(&stmt->lifecycleMutex);

    bool canRevive = !stmt->removing &&
        (stmt->detailsLen > 0 || stmt->keepRemovalPending);
    if (!canRevive) {
        pthread_mutex_unlock(&stmt->lifecycleMutex);
        pthread_mutex_unlock(&stmt->detailsMutex);
        return false;
    }

    bool alreadyHasVmap = false;
    for (int i = 0; i < stmt->detailsLen; i++) {
        if (versionMapEqual(stmt->details[i].versionMap, vmap)) {
            alreadyHasVmap = true;
            break;
        }
    }

    if (stmt->detailsLen == stmt->detailsCap) {
        stmt->detailsCap = stmt->detailsCap == 0 ? 4 : stmt->detailsCap * 2;
        stmt->details = realloc(stmt->details, sizeof(StatementDetails) * stmt->detailsCap);
    }
    statementDetailInit(&stmt->details[stmt->detailsLen],
                        parentMatch, vmap, keepMs,
                        sourceFileName, sourceLineNumber,
                        destructor, parentMatchPtr, inheritDestructorsFromMatch);
    stmt->detailsLen++;
    atomic_store(&stmt->parentCount, stmt->detailsLen);

    if (stmt->keepRemovalPending) {
        stmt->keepRemovalPending = false;
        stmt->keepGeneration++;
        versionMapDropRef(stmt->keepVersionMap);
        stmt->keepVersionMap = NULL;
    }

    pthread_mutex_unlock(&stmt->lifecycleMutex);

    if (vmap != NULL && !alreadyHasVmap) {
        if (!dbRegisterStatementForVersionMap(db, statementRef(db, stmt), vmap)) {
            // A version in vmap was concurrently reaped; undo this detail!
            stmt->detailsLen--;
            statementDetailDestroy(&stmt->details[stmt->detailsLen]);
            atomic_store(&stmt->parentCount, stmt->detailsLen);
            pthread_mutex_unlock(&stmt->detailsMutex);
            // Check if statement needs removal (it was kept alive only by this)
            return false;
        }
    }

    pthread_mutex_unlock(&stmt->detailsMutex);

    if (outIsNewVmap) { *outIsNewVmap = !alreadyHasVmap; }
    return true;
}

// Helper: after removing one or more details under detailsMutex, check if
// detailsLen hit 0 and decide whether to remove immediately or schedule keep.
// Must be called with detailsMutex held; unlocks detailsMutex before returning!
static void statementMaybeTriggerRemovalUnlock(Db* db, Statement* stmt,
                                               long keepMs, VersionMap* keepVmap,
                                               bool ignoreKeep) {
    bool removeNow = false;
    bool scheduleKeepRemoval = false;
    uint64_t keepGeneration = 0;

    pthread_mutex_lock(&stmt->lifecycleMutex);
    atomic_store(&stmt->parentCount, stmt->detailsLen);
    if (!stmt->removing && stmt->detailsLen == 0) {
        if (!ignoreKeep && keepMs > 0) {
            versionMapDropRef(stmt->keepVersionMap);
            stmt->keepVersionMap = versionMapRef(keepVmap);
            stmt->keepRemovalPending = true;
            keepGeneration = ++stmt->keepGeneration;
            scheduleKeepRemoval = true;
        } else {
            versionMapDropRef(stmt->keepVersionMap);
            stmt->keepVersionMap = NULL;
            stmt->keepRemovalPending = false;
            stmt->removing = true;
            removeNow = true;
        }
    }
    pthread_mutex_unlock(&stmt->lifecycleMutex);
    pthread_mutex_unlock(&stmt->detailsMutex);

    if (scheduleKeepRemoval) {
        sysmonScheduleRemoveAfter(statementRef(db, stmt), (int)keepMs,
                                  keepGeneration);
    } else if (removeNow) {
        statementRemoveSelf(db, stmt, true);
    }
}

static void statementRemoveDetailsForParent(Db* db, Statement* stmt, MatchRef parentMatch) {
    pthread_mutex_lock(&stmt->detailsMutex);
    long maxKeepMs = 0;
    VersionMap* keepVmap = NULL;
    int removed = 0;
    int writeIdx = 0;
    for (int i = 0; i < stmt->detailsLen; i++) {
        if (stmt->details[i].parentMatch.val == parentMatch.val) {
            if (stmt->details[i].keepMs > maxKeepMs) {
                maxKeepMs = stmt->details[i].keepMs;
                versionMapDropRef(keepVmap);
                keepVmap = versionMapRef(stmt->details[i].versionMap);
            }
            statementDetailDestroy(&stmt->details[i]);
            removed++;
        } else {
            if (writeIdx != i) {
                stmt->details[writeIdx] = stmt->details[i];
            }
            writeIdx++;
        }
    }
    stmt->detailsLen = writeIdx;
    if (removed == 0) {
        versionMapDropRef(keepVmap);
        pthread_mutex_unlock(&stmt->detailsMutex);
        return;
    }
    statementMaybeTriggerRemovalUnlock(db, stmt, maxKeepMs, keepVmap, false);
    versionMapDropRef(keepVmap);
}

static void statementRemoveDetailsForVersion(Db* db, Statement* stmt, AtomicallyVersion* oldVer) {
    pthread_mutex_lock(&stmt->detailsMutex);
    int removed = 0;
    int writeIdx = 0;
    for (int i = 0; i < stmt->detailsLen; i++) {
        if (versionMapContainsVersion(stmt->details[i].versionMap, oldVer)) {
            statementDetailDestroy(&stmt->details[i]);
            removed++;
        } else {
            if (writeIdx != i) {
                stmt->details[writeIdx] = stmt->details[i];
            }
            writeIdx++;
        }
    }
    stmt->detailsLen = writeIdx;

    bool reapKept = (stmt->detailsLen == 0 &&
                     stmt->keepVersionMap != NULL &&
                     versionMapContainsVersion(stmt->keepVersionMap, oldVer));
    if (removed == 0 && !reapKept) {
        pthread_mutex_unlock(&stmt->detailsMutex);
        return;
    }
    // Superseded version reap bypasses keepMs so old versions disappear cleanly
    // as soon as the newer version has converged.
    statementMaybeTriggerRemovalUnlock(db, stmt, 0, NULL, true);
}

// Used by Hold! and dbRetractStatements (removes one unparented detail, or if
// none, one detail).
void statementDecrParentCountAndMaybeRemoveSelf(Db* db, Statement* stmt) {
    pthread_mutex_lock(&stmt->detailsMutex);
    if (stmt->detailsLen == 0) {
        pthread_mutex_unlock(&stmt->detailsMutex);
        return;
    }
    // Prefer removing an unparented unversioned detail (Hold!/Assert!),
    // then any unparented detail (Claim -init/-next), else last detail.
    int victim = -1;
    for (int i = 0; i < stmt->detailsLen; i++) {
        if (matchRefIsNull(stmt->details[i].parentMatch) &&
            stmt->details[i].versionMap == NULL) {
            victim = i;
            break;
        }
    }
    if (victim == -1) {
        for (int i = 0; i < stmt->detailsLen; i++) {
            if (matchRefIsNull(stmt->details[i].parentMatch)) {
                victim = i;
                break;
            }
        }
    }
    if (victim == -1) {
        victim = stmt->detailsLen - 1;
    }

    long keepMs = stmt->details[victim].keepMs;
    VersionMap* keepVmap = keepMs > 0 ? versionMapRef(stmt->details[victim].versionMap) : NULL;
    statementDetailDestroy(&stmt->details[victim]);
    for (int i = victim; i < stmt->detailsLen - 1; i++) {
        stmt->details[i] = stmt->details[i + 1];
    }
    stmt->detailsLen--;

    statementMaybeTriggerRemovalUnlock(db, stmt, keepMs, keepVmap, false);
    versionMapDropRef(keepVmap);
}

// Carry out a keep timer only if it still belongs to the same zero-parent
// lifecycle generation. Reviving a statement makes older timers no-ops.
void statementKeepExpired(Db* db, Statement* stmt, uint64_t keepGeneration) {
    bool removeNow = false;

    pthread_mutex_lock(&stmt->detailsMutex);
    pthread_mutex_lock(&stmt->lifecycleMutex);
    if (!stmt->removing &&
        stmt->keepRemovalPending &&
        stmt->keepGeneration == keepGeneration &&
        atomic_load(&stmt->parentCount) == 0) {
        versionMapDropRef(stmt->keepVersionMap);
        stmt->keepVersionMap = NULL;
        stmt->keepRemovalPending = false;
        stmt->removing = true;
        removeNow = true;
    }
    pthread_mutex_unlock(&stmt->lifecycleMutex);
    pthread_mutex_unlock(&stmt->detailsMutex);

    if (removeNow) {
        statementRemoveSelf(db, stmt, true);
    }
}

// Call statementRemoveSelf when ALL of the statement's supports
// are removed (detailsLen / parentCount has hit 0).
void statementRemoveSelf(Db* db, Statement* stmt, bool doDeindex) {
    assert(atomic_load(&stmt->parentCount) == 0);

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
    (void)db;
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

WhenKind matchWhenKind(Match* m) {
    return m->whenKind;
}

VersionMap* matchBodyVersionMap(Match* m) {
    return (m != NULL && m->exec != NULL) ? versionMapRef(m->exec->bodyVmap) : NULL;
}

static MatchRef matchNew(Db* db, int workerThreadIndex, WhenKind whenKind,
                         int nParents, StatementRef parents[],
                         VersionMap* bodyVmap, VersionMap* inflightVmap) {
    MatchRef ret;
    Match* match = NULL;

    // Look for a free match slot to use:
    while (1) {
        int32_t idx = db->matchPoolNextIdx++;
        if (idx == 0) { continue; } // skip null match
        match = &db->matchPool[idx];

        GenRc oldGenRc = match->genRc;
        if (oldGenRc.rc == 0 && !oldGenRc.alive &&
            atomic_load_explicit(&match->slotState, memory_order_acquire) == MATCH_SLOT_FREE) {
            GenRc newGenRc = oldGenRc;
            newGenRc.alive = true;

            if (atomic_compare_exchange_weak(&match->genRc, &oldGenRc, newGenRc)) {
                ret = (MatchRef) { .gen = newGenRc.gen, .idx = idx };
                break;
            }
        }
    }

    // Exclusive access to match.
    atomic_store_explicit(&match->slotState, MATCH_SLOT_LIVE, memory_order_relaxed);
    atomic_store(&match->isCompleted, false);
    match->whenKind = whenKind;
    match->nParents = nParents;
    for (int i = 0; i < nParents && i < 2; i++) {
        match->parents[i] = parents[i];
    }

    MatchExec* exec = calloc(1, sizeof(MatchExec));
    exec->workerThreadIndex = workerThreadIndex;
    exec->bodyVmap = versionMapRef(bodyVmap);
    if (inflightVmap != NULL) {
        for (int i = 0; i < inflightVmap->nEntries; i++) {
            AtomicallyVersion* v = inflightVmap->entries[i];
            atomicallyVersionRetain(v);
            arrput(exec->heldInflight, v);
        }
    }
    match->exec = exec;
    match->children = NULL;
    match->vmaps = NULL;
    match->ownedSequences = NULL;

    pthread_mutexattr_t mta;
    pthread_mutexattr_init(&mta);
    pthread_mutexattr_settype(&mta, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&match->childStatementsMutex, &mta);
    pthread_mutexattr_destroy(&mta);

    destructorSetInit(&match->destructorSet);
    pthread_mutex_init(&match->destructorSetMutex, NULL);

    return ret;
}

static void matchDestroy(Match* match) {
    assert(atomic_load_explicit(&match->slotState, memory_order_relaxed) == MATCH_SLOT_REMOVING);

    // Fire any destructors.
    pthread_mutex_lock(&match->destructorSetMutex);
    destructorSetReleaseAll(&match->destructorSet);
    pthread_mutex_unlock(&match->destructorSetMutex);
    pthread_mutex_destroy(&match->destructorSetMutex);

    pthread_mutex_lock(&match->childStatementsMutex);
    for (ptrdiff_t i = 0; i < arrlen(match->vmaps); i++) {
        versionMapDropRef(match->vmaps[i]);
    }
    arrfree(match->vmaps);
    arrfree(match->children);
    arrfree(match->ownedSequences);

    if (match->exec != NULL) {
        assert(arrlen(match->exec->pendingPins) == 0);
        arrfree(match->exec->pendingPins);
        for (ptrdiff_t i = 0; i < arrlen(match->exec->heldInflight); i++) {
            atomicallyVersionRelease(match->exec->heldInflight[i]);
        }
        arrfree(match->exec->heldInflight);
        versionMapDropRef(match->exec->bodyVmap);
        free(match->exec);
        match->exec = NULL;
    }
    pthread_mutex_unlock(&match->childStatementsMutex);
    pthread_mutex_destroy(&match->childStatementsMutex);

    // Release store: synchronizes with matchNew's acquire load so that
    // all writes above are visible before the slot is reused.
    atomic_store_explicit(&match->slotState, MATCH_SLOT_FREE, memory_order_release);
}

// You must call this with childStatementsMutex held.
static void matchAddChildStatement(Db* db, Match* match, StatementRef child, bool isNonAtomicChild) {
    bool isAtomic = !isNonAtomicChild && match->whenKind == WHEN_NORMAL;
    for (ptrdiff_t i = 0; i < arrlen(match->children); i++) {
        if (match->children[i].ref.val == child.val) {
            if (isAtomic) { match->children[i].isAtomic = true; }
            return;
        }
    }
    // Lazily prune dead children before growing the array.
    if (match->children != NULL && arrlen(match->children) == arrcap(match->children)) {
        ptrdiff_t writeIdx = 0;
        for (ptrdiff_t i = 0; i < arrlen(match->children); i++) {
            if (statementCheck(db, match->children[i].ref)) {
                match->children[writeIdx++] = match->children[i];
            }
        }
        arrsetlen(match->children, writeIdx);
    }
    arrput(match->children, ((MatchChild) { .ref = child, .isAtomic = isAtomic }));
}

static StatementRef* matchSnapshotAtomicChildrenLocked(Match* match, int* outCount) {
    *outCount = 0;
    if (match->whenKind != WHEN_NORMAL || arrlen(match->children) == 0) {
        return NULL;
    }
    int n = 0;
    for (ptrdiff_t i = 0; i < arrlen(match->children); i++) {
        if (match->children[i].isAtomic) { n++; }
    }
    if (n == 0) { return NULL; }
    StatementRef* refs = malloc(sizeof(StatementRef) * n);
    int idx = 0;
    for (ptrdiff_t i = 0; i < arrlen(match->children); i++) {
        if (match->children[i].isAtomic) {
            refs[idx++] = match->children[i].ref;
        }
    }
    *outCount = n;
    return refs;
}

static bool matchHasVmapLocked(Match* match, const VersionMap* vmap) {
    for (ptrdiff_t i = 0; i < arrlen(match->vmaps); i++) {
        if (versionMapEqual(match->vmaps[i], vmap)) {
            return true;
        }
    }
    return false;
}

static bool matchHasPendingPinLocked(Match* match, const VersionMap* vmap) {
    if (match->exec == NULL) { return false; }
    for (ptrdiff_t i = 0; i < arrlen(match->exec->pendingPins); i++) {
        if (versionMapEqual(match->exec->pendingPins[i], vmap)) {
            return true;
        }
    }
    return false;
}

bool matchRetractStatement(Db* db, Match* match, StatementRef ref) {
    if (match == NULL) { return false; }

    bool removed = false;
    pthread_mutex_lock(&match->childStatementsMutex);
    if (atomic_load_explicit(&match->slotState, memory_order_relaxed) == MATCH_SLOT_LIVE) {
        for (ptrdiff_t i = 0; i < arrlen(match->children); i++) {
            if (match->children[i].ref.val == ref.val) {
                arrdelswap(match->children, i);
                removed = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&match->childStatementsMutex);

    if (!removed) { return false; }

    Statement* stmt = statementAcquire(db, ref);
    if (stmt != NULL) {
        statementRemoveDetailsForParent(db, stmt, matchRef(db, match));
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
    pthread_mutex_lock(&stmt->detailsMutex);
    pthread_mutex_lock(&match->destructorSetMutex);
    for (int i = 0; i < stmt->detailsLen; i++) {
        destructorSetInherit(&match->destructorSet, &stmt->details[i].destructorSet);
    }
    pthread_mutex_unlock(&match->destructorSetMutex);
    pthread_mutex_unlock(&stmt->detailsMutex);
}

bool matchIsAlive(Match* match) {
    GenRc state = match->genRc;
    return state.alive;
}

void matchRemoveSelf(Db* db, Match* match) {
    pthread_mutex_lock(&match->childStatementsMutex);
    if (atomic_load_explicit(&match->slotState, memory_order_relaxed) != MATCH_SLOT_LIVE) {
        pthread_mutex_unlock(&match->childStatementsMutex);
        return;
    }
    atomic_store_explicit(&match->slotState, MATCH_SLOT_REMOVING, memory_order_relaxed);
    genRcMarkAsDead(&match->genRc);

    MatchChild* children = match->children;
    match->children = NULL;

    // Steal any pendingPins so we discharge their inflight counts cleanly.
    VersionMap** abandonedPins = NULL;
    int cancelWorkerIdx = -1;
    if (match->exec != NULL) {
        abandonedPins = match->exec->pendingPins;
        match->exec->pendingPins = NULL;
        cancelWorkerIdx = match->exec->workerThreadIndex;
    }

    // Steal ownedSequences so we tombstone any still owned by this Match.
    Atomically** ownedSeqs = match->ownedSequences;
    match->ownedSequences = NULL;

    pthread_mutex_unlock(&match->childStatementsMutex);

    MatchRef selfRef = matchRef(db, match);

    for (ptrdiff_t i = 0; i < arrlen(children); i++) {
        Statement* child = statementAcquire(db, children[i].ref);
        if (child != NULL) {
            statementRemoveDetailsForParent(db, child, selfRef);
            statementRelease(db, child);
        }
    }
    arrfree(children);

    for (ptrdiff_t i = 0; i < arrlen(abandonedPins); i++) {
        versionMapInflightDecr(db, abandonedPins[i]);
        versionMapDropRef(abandonedPins[i]);
    }
    arrfree(abandonedPins);

    for (ptrdiff_t i = 0; i < arrlen(ownedSeqs); i++) {
        dbReleaseSequenceOwner(db, ownedSeqs[i], selfRef);
    }
    arrfree(ownedSeqs);

    if (cancelWorkerIdx >= 0 && !atomic_load(&match->isCompleted)) {
        workerRequestCancellation(cancelWorkerIdx, selfRef);
    }
}

static void matchPropagatePin(Db* db, Match* match, VersionMap* pinVmap,
                              StatementRef* childRefs, int nChildRefs) {
    if (match->whenKind != WHEN_NORMAL || nChildRefs == 0) {
        return;
    }
    MatchRef mRef = matchRef(db, match);
    for (int i = 0; i < nChildRefs; i++) {
        Statement* child = statementAcquire(db, childRefs[i]);
        if (child == NULL) { continue; }

        bool isNewVmap = false;
        bool added = statementAddDetail(db, child, mRef, pinVmap,
                                        0, statementSourceFileName(child),
                                        statementSourceLineNumber(child),
                                        NULL, match, NULL, &isNewVmap);
        if (added && isNewVmap && db->onInsert != NULL) {
            epochBegin();
            const Trie* currentTrie = db->clauseToStatementRef;
            db->onInsert(childRefs[i], pinVmap, currentTrie);
            epochEnd();
        }
        statementRelease(db, child);
    }
}

void dbFinishMatch(Db* db, Match* match) {
    // 1. Mark bodyFinished and steal transient MatchExec + snapshot atomic children.
    pthread_mutex_lock(&match->childStatementsMutex);
    atomic_store(&match->isCompleted, true);

    bool alive = (atomic_load_explicit(&match->slotState, memory_order_relaxed) == MATCH_SLOT_LIVE);

    MatchExec* exec = match->exec;
    match->exec = NULL;

    VersionMap** pins = exec != NULL ? exec->pendingPins : NULL;
    if (exec != NULL) { exec->pendingPins = NULL; }
    ptrdiff_t nPins = arrlen(pins);

    int nAtomicChildren = 0;
    StatementRef* atomicChildren = (alive && nPins > 0)
        ? matchSnapshotAtomicChildrenLocked(match, &nAtomicChildren) : NULL;

    // Attach each drained pinVmap to match->vmaps while holding mutex
    // (if match is still alive and pinVmap hasn't already been reaped).
    bool* pinActive = nPins > 0 ? calloc(nPins, sizeof(bool)) : NULL;
    if (alive) {
        MatchRef mRef = matchRef(db, match);
        for (ptrdiff_t i = 0; i < nPins; i++) {
            if (!matchHasVmapLocked(match, pins[i])) {
                if (dbRegisterMatchForVersionMap(db, mRef, pins[i])) {
                    arrput(match->vmaps, versionMapRef(pins[i]));
                    pinActive[i] = true;
                }
            }
        }

        // Strip any vmaps that were superseded while body was running.
        ptrdiff_t writeIdx = 0;
        for (ptrdiff_t i = 0; i < arrlen(match->vmaps); i++) {
            if (versionMapNotSuperseded(match->vmaps[i])) {
                match->vmaps[writeIdx++] = match->vmaps[i];
            } else {
                versionMapDropRef(match->vmaps[i]);
            }
        }
        if (match->vmaps != NULL) { arrsetlen(match->vmaps, writeIdx); }
    }

    bool shouldRemoveNow = alive && (arrlen(match->vmaps) == 0);
    pthread_mutex_unlock(&match->childStatementsMutex);

    // 2. Propagate each drained pin to atomic child statements, then release
    //    each pin's inflight count.
    for (ptrdiff_t i = 0; i < nPins; i++) {
        if (pinActive[i]) {
            matchPropagatePin(db, match, pins[i], atomicChildren, nAtomicChildren);
        }
        versionMapInflightDecr(db, pins[i]);
        versionMapDropRef(pins[i]);
    }
    free(pinActive);
    arrfree(pins);
    free(atomicChildren);

    // 3. Discharge all held inflight versions (body + Claim -next) and free exec.
    if (exec != NULL) {
        for (ptrdiff_t i = 0; i < arrlen(exec->heldInflight); i++) {
            dbAtomicallyVersionInflightDecr(db, exec->heldInflight[i]);
            atomicallyVersionRelease(exec->heldInflight[i]);
        }
        arrfree(exec->heldInflight);
        versionMapDropRef(exec->bodyVmap);
        free(exec);
    }

    // 4. If all vmaps of this match were reaped while the body was running,
    //    remove the match now.
    if (shouldRemoveNow) {
        matchRemoveSelf(db, match);
    }
}

////////////////////////////////////////////////////////////
// Database:
////////////////////////////////////////////////////////////

Db* dbNew(void) {
    Db* ret = calloc(sizeof(Db), 1);

    ret->statementPool[0].genRc = (GenRc) { .gen = -1, .rc = 0 };
    ret->statementPoolNextIdx = 1;

    ret->matchPool[0].genRc = (GenRc) { .gen = -1, .rc = 0 };
    ret->matchPoolNextIdx = 1;

    ret->clauseToStatementRef = trieNew();

    mutexInit(&ret->atomicallysMutex);

    return ret;
}

// Used by trie-graph.folk. Avoid if you can.
void dbLockClauseToStatementRef(Db* db) {
    (void)db;
    epochBegin();
}
const Trie* dbGetClauseToStatementRef(Db* db) {
    return db->clauseToStatementRef;
}
void dbUnlockClauseToStatementRef(Db* db) {
    (void)db;
    epochEnd();
}

void dbSetOnInsertCallback(Db* db, DbOnInsertFn onInsert) {
    db->onInsert = onInsert;
}
void dbSetOnConvergedCallback(Db* db, DbOnConvergedFn onConverged) {
    db->onConverged = onConverged;
}
void dbSetOnLookaheadWakeCallback(Db* db, DbOnLookaheadWakeFn onLookaheadWake) {
    db->onLookaheadWake = onLookaheadWake;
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

////////////////////////////////////////////////////////////
// Atomically, Convergence, and Reaping:
////////////////////////////////////////////////////////////

Atomically* dbGetOrCreateAtomically(Db* db, const char* key) {
    mutexLock(&db->atomicallysMutex);

    Atomically* atomically = NULL;
    size_t cap = sizeof(db->atomicallys) / sizeof(db->atomicallys[0]);
    for (size_t i = 0; i < cap; i++) {
        if (db->atomicallys[i].key != NULL &&
            strcmp(db->atomicallys[i].key, key) == 0) {
            atomically = &db->atomicallys[i];
            break;
        }
    }
    if (atomically == NULL) {
        for (size_t i = 0; i < cap; i++) {
            if (db->atomicallys[i].key == NULL) {
                atomically = &db->atomicallys[i];
                pthread_mutex_init(&atomically->mutex, NULL);
                atomic_store(&atomically->nextVersion, 0);
                atomic_store(&atomically->latestConvergedNumber, -1);
                atomically->ownerMatch = MATCH_REF_NULL;
                atomically->lastInitVersion = -1;
                atomically->allVersions = NULL;
                atomic_store(&atomically->key, strdup(key));
                break;
            }
        }
    }
    if (atomically == NULL) {
        fprintf(stderr, "dbGetOrCreateAtomically: Ran out of Atomically slots\n");
        exit(1);
    }
    mutexUnlock(&db->atomicallysMutex);
    return atomically;
}

static void dbReleaseSequenceOwner(Db* db, Atomically* atomically, MatchRef dyingOwner) {
    AtomicallyVersion* tombVer = NULL;

    pthread_mutex_lock(&atomically->mutex);
    if (atomically->ownerMatch.val == dyingOwner.val) {
        atomically->ownerMatch = MATCH_REF_NULL;
        int ver = atomic_fetch_add(&atomically->nextVersion, 1);
        tombVer = atomicallyGetOrCreateVersionLocked(atomically, ver);
        assert(!tombVer->isNext);
        tombVer->isInit = true;
        if (ver > atomically->lastInitVersion) {
            atomically->lastInitVersion = ver;
        }
        atomic_fetch_add(&tombVer->inflightCount, 1);
        atomicallyVersionRetain(tombVer);
    }
    pthread_mutex_unlock(&atomically->mutex);

    if (tombVer != NULL) {
        dbAtomicallyVersionInflightDecr(db, tombVer);
        atomicallyVersionRelease(tombVer);
    }
}

VersionMap* dbAcquireInitVersion(Db* db, Atomically* atomically,
                                 Match* curMatch, bool isDetached,
                                 bool* outDropped) {
    if (outDropped) { *outDropped = false; }

    bool isSelfReset = false;
    int selfCurVer = -1;
    if (curMatch != NULL && curMatch->exec != NULL && !isDetached) {
        AtomicallyVersion* selfCur = versionMapFindAtomically(curMatch->exec->bodyVmap, atomically);
        if (selfCur != NULL) {
            isSelfReset = true;
            selfCurVer = selfCur->version;
        }
    }

    bool claimOwnerOnMatch = false;
    MatchRef ownerRef = MATCH_REF_NULL;

    pthread_mutex_lock(&atomically->mutex);
    if (isSelfReset && atomically->lastInitVersion > selfCurVer) {
        // Stale self-reset: a newer -init or owner-death tombstone already
        // superseded our version (FolkAtomic.tla HasNewerInit).
        pthread_mutex_unlock(&atomically->mutex);
        if (outDropped) { *outDropped = true; }
        return NULL;
    }

    int ver = atomic_fetch_add(&atomically->nextVersion, 1);
    AtomicallyVersion* v = atomicallyGetOrCreateVersionLocked(atomically, ver);
    assert(!v->isNext);
    v->isInit = true;
    if (ver > atomically->lastInitVersion) {
        atomically->lastInitVersion = ver;
    }
    atomic_fetch_add(&v->inflightCount, 1);
    atomicallyVersionRetain(v);

    if (isDetached || curMatch == NULL) {
        atomically->ownerMatch = MATCH_REF_NULL;
    } else if (!isSelfReset) {
        ownerRef = matchRef(db, curMatch);
        atomically->ownerMatch = ownerRef;
        claimOwnerOnMatch = true;
    }
    // If isSelfReset: preserve outer ownerMatch!
    pthread_mutex_unlock(&atomically->mutex);

    if (claimOwnerOnMatch) {
        bool matchStillAlive = false;
        pthread_mutex_lock(&curMatch->childStatementsMutex);
        if (atomic_load_explicit(&curMatch->slotState, memory_order_relaxed) == MATCH_SLOT_LIVE) {
            matchStillAlive = true;
            bool alreadyTracked = false;
            for (ptrdiff_t i = 0; i < arrlen(curMatch->ownedSequences); i++) {
                if (curMatch->ownedSequences[i] == atomically) {
                    alreadyTracked = true;
                    break;
                }
            }
            if (!alreadyTracked) {
                arrput(curMatch->ownedSequences, atomically);
            }
        }
        pthread_mutex_unlock(&curMatch->childStatementsMutex);

        if (!matchStillAlive) {
            // curMatch died concurrently before we could record ownership;
            // release/tombstone immediately if we are still the owner.
            dbReleaseSequenceOwner(db, atomically, ownerRef);
        }
    }

    VersionMap* ret = versionMapSingleton(v);
    atomicallyVersionRelease(v);
    return ret;
}

VersionMap* dbAcquireNextVersion(Db* db, Atomically* atomically, Match* match,
                                 bool* outDropped, const char** outError) {
    (void)db;
    if (outDropped) { *outDropped = false; }
    if (outError) { *outError = NULL; }

    if (match == NULL || match->exec == NULL) {
        if (outError) { *outError = "Claim -next requires an enclosing atomic match"; }
        return NULL;
    }

    AtomicallyVersion* curV = versionMapFindAtomically(match->exec->bodyVmap, atomically);
    if (curV == NULL) {
        if (outError) { *outError = "Claim -next key is not in current match's version map"; }
        return NULL;
    }

    int nextVer = curV->version + 1;

    pthread_mutex_lock(&atomically->mutex);
    // Drop stale -next if nextVer already converged or was already claimed by -init.
    if (nextVer <= atomic_load(&atomically->latestConvergedNumber)) {
        pthread_mutex_unlock(&atomically->mutex);
        if (outDropped) { *outDropped = true; }
        return NULL;
    }
    AtomicallyVersion* v = atomicallyFindVersionLocked(atomically, nextVer);
    if (v != NULL && v->isInit) {
        pthread_mutex_unlock(&atomically->mutex);
        if (outDropped) { *outDropped = true; }
        return NULL;
    }
    if (v == NULL) {
        v = atomicallyGetOrCreateVersionLocked(atomically, nextVer);
    }
    v->isNext = true;
    int curAlloc = atomic_load(&atomically->nextVersion);
    while (curAlloc <= nextVer &&
           !atomic_compare_exchange_weak(&atomically->nextVersion, &curAlloc, nextVer + 1)) {
    }
    atomicallyVersionRetain(v);
    pthread_mutex_unlock(&atomically->mutex);

    // Ensure match holds an inflightCount on v until match finishes its body.
    pthread_mutex_lock(&match->childStatementsMutex);
    if (match->exec != NULL) {
        bool alreadyHeld = false;
        for (ptrdiff_t i = 0; i < arrlen(match->exec->heldInflight); i++) {
            if (match->exec->heldInflight[i] == v) {
                alreadyHeld = true;
                break;
            }
        }
        if (!alreadyHeld) {
            atomic_fetch_add(&v->inflightCount, 1);
            atomicallyVersionRetain(v);
            arrput(match->exec->heldInflight, v);
        }
    }
    pthread_mutex_unlock(&match->childStatementsMutex);

    VersionMap* ret = versionMapSingleton(v);
    atomicallyVersionRelease(v);
    return ret;
}

int dbAtomicallyVersionInflightCount(AtomicallyVersion* atomicallyVersion) {
    return atomic_load(&atomicallyVersion->inflightCount);
}
int dbAtomicallyVersionNumber(AtomicallyVersion* atomicallyVersion) {
    return atomicallyVersion->version;
}
const char* dbAtomicallyVersionKey(AtomicallyVersion* atomicallyVersion) {
    return atomicallyVersion->atomically->key;
}
Atomically* dbAtomicallyVersionAtomically(AtomicallyVersion* atomicallyVersion) {
    return atomicallyVersion->atomically;
}
int dbAtomicallyLatestConverged(Atomically* atomically) {
    return atomic_load(&atomically->latestConvergedNumber);
}
bool dbAtomicallyHasPending(Db* db, const char* key) {
    mutexLock(&db->atomicallysMutex);
    Atomically* atomically = NULL;
    size_t cap = sizeof(db->atomicallys) / sizeof(db->atomicallys[0]);
    for (size_t i = 0; i < cap; i++) {
        if (db->atomicallys[i].key != NULL &&
            strcmp(db->atomicallys[i].key, key) == 0) {
            atomically = &db->atomicallys[i];
            break;
        }
    }
    mutexUnlock(&db->atomicallysMutex);
    if (atomically == NULL) { return false; }
    int nextVer = atomic_load(&atomically->nextVersion);
    int latestConv = atomic_load(&atomically->latestConvergedNumber);
    return nextVer > latestConv + 1;
}

static void dbAtomicallyVersionInflightIncr(AtomicallyVersion* atomicallyVersion) {
    atomic_fetch_add(&atomicallyVersion->inflightCount, 1);
}

static void dbAtomicallyVersionInflightDecr(Db* db, AtomicallyVersion* atomicallyVersion) {
    int prev = atomic_fetch_sub(&atomicallyVersion->inflightCount, 1);
    assert(prev > 0);
    if (prev == 1) {
        dbTryConverge(db, atomicallyVersion->atomically);
    }
}

static StatementRef* snapshotStatementEdges(const ListOfEdgeTo* list, int* outCount) {
    if (list == NULL || list->nEdges == 0) {
        *outCount = 0;
        return NULL;
    }
    int n = (int)list->nEdges;
    StatementRef* refs = malloc(sizeof(StatementRef) * n);
    for (int i = 0; i < n; i++) {
        refs[i] = (StatementRef) { .val = list->edges[i] };
    }
    *outCount = n;
    return refs;
}

static void dbReapVersion(Db* db, AtomicallyVersion* oldVer) {
    // 1. Reap StatementDetails mentioning oldVer.
    if (oldVer->statements != NULL) {
        for (size_t i = 0; i < oldVer->statements->nEdges; i++) {
            StatementRef sRef = { .val = oldVer->statements->edges[i] };
            Statement* stmt = statementAcquire(db, sRef);
            if (stmt != NULL) {
                statementRemoveDetailsForVersion(db, stmt, oldVer);
                statementRelease(db, stmt);
            }
        }
    }

    // 2. Reap Match vmaps mentioning oldVer.
    if (oldVer->matches != NULL) {
        for (size_t i = 0; i < oldVer->matches->nEdges; i++) {
            MatchRef mRef = { .val = oldVer->matches->edges[i] };
            Match* m = matchAcquire(db, mRef);
            if (m == NULL) { continue; }

            bool shouldRemove = false;
            pthread_mutex_lock(&m->childStatementsMutex);
            if (atomic_load_explicit(&m->slotState, memory_order_relaxed) == MATCH_SLOT_LIVE) {
                ptrdiff_t writeIdx = 0;
                for (ptrdiff_t j = 0; j < arrlen(m->vmaps); j++) {
                    if (versionMapContainsVersion(m->vmaps[j], oldVer)) {
                        versionMapDropRef(m->vmaps[j]);
                    } else {
                        m->vmaps[writeIdx++] = m->vmaps[j];
                    }
                }
                if (m->vmaps != NULL) { arrsetlen(m->vmaps, writeIdx); }

                if (m->exec == NULL && arrlen(m->vmaps) == 0) {
                    shouldRemove = true;
                }
            }
            pthread_mutex_unlock(&m->childStatementsMutex);

            if (shouldRemove) {
                matchRemoveSelf(db, m);
            }
            matchRelease(db, m);
        }
    }
}

static void dbTryConverge(Db* db, Atomically* atomically) {
    while (true) {
        pthread_mutex_lock(&atomically->mutex);
        int nextVer = atomic_load(&atomically->latestConvergedNumber) + 1;
        AtomicallyVersion* v = atomicallyFindVersionLocked(atomically, nextVer);
        if (v == NULL ||
            v->hasConverged ||
            !(v->isInit || v->isNext) ||
            atomic_load(&v->inflightCount) != 0) {
            pthread_mutex_unlock(&atomically->mutex);
            return;
        }

        // Advance latestConvergedNumber!
        v->hasConverged = true;
        atomic_store(&atomically->latestConvergedNumber, nextVer);

        // Hold a temporary barrier inflightCount on nextVer + 1 so nextVer + 1
        // cannot converge before When -converged discovery & lookahead wakeup finish.
        AtomicallyVersion* barrierVer = atomicallyGetOrCreateVersionLocked(atomically, nextVer + 1);
        atomicallyVersionRetain(barrierVer);
        atomic_fetch_add(&barrierVer->inflightCount, 1);

        // Snapshot statements in `v` for When -converged discovery.
        atomicallyVersionRetain(v);
        int nConvStmts = 0;
        StatementRef* convStmts = snapshotStatementEdges(v->statements, &nConvStmts);

        // Snapshot statements in `nextVer + ATOMICALLY_MAX_LOOKAHEAD` for lookahead wakeup.
        AtomicallyVersion* wakeVer = atomicallyFindVersionLocked(atomically, nextVer + ATOMICALLY_MAX_LOOKAHEAD);
        int nWakeStmts = 0;
        StatementRef* wakeStmts = NULL;
        if (wakeVer != NULL) {
            atomicallyVersionRetain(wakeVer);
            wakeStmts = snapshotStatementEdges(wakeVer->statements, &nWakeStmts);
        }

        // Collect all superseded versions (< nextVer) to reap.
        int reapCap = 8;
        int nToReap = 0;
        AtomicallyVersion** toReap = malloc(sizeof(AtomicallyVersion*) * reapCap);
        AtomicallyVersionList** pp = &atomically->allVersions;
        while (*pp != NULL) {
            AtomicallyVersion* cand = (*pp)->version;
            if (cand->version < nextVer && !cand->reaped) {
                cand->reaped = true;
                if (nToReap == reapCap) {
                    reapCap *= 2;
                    toReap = realloc(toReap, sizeof(AtomicallyVersion*) * reapCap);
                }
                toReap[nToReap++] = cand; // transfers allVersions ref to toReap
                AtomicallyVersionList* deadNode = *pp;
                *pp = deadNode->next;
                free(deadNode);
            } else {
                pp = &(*pp)->next;
            }
        }

        pthread_mutex_unlock(&atomically->mutex);

        // 1. Reap superseded versions (< nextVer) first so completed
        //    When -converged matches from older versions are cleaned up before
        //    spawning When -converged matches for `nextVer` (important when
        //    the same clause is carried forward into `nextVer`).
        for (int i = 0; i < nToReap; i++) {
            dbReapVersion(db, toReap[i]);
            atomicallyVersionRelease(toReap[i]);
        }
        free(toReap);

        // 2. Discover & spawn When -converged matches for `v`.
        if (db->onConverged != NULL && nConvStmts > 0) {
            db->onConverged(convStmts, nConvStmts, v);
        }
        free(convStmts);
        atomicallyVersionRelease(v);

        // 3. Wake lookahead-deferred statements in `wakeVer`.
        if (wakeVer != NULL) {
            if (db->onLookaheadWake != NULL && nWakeStmts > 0) {
                db->onLookaheadWake(wakeStmts, nWakeStmts, wakeVer);
            }
            free(wakeStmts);
            atomicallyVersionRelease(wakeVer);
        }

        // 4. Release the barrier on nextVer + 1. If its inflightCount drops to 0,
        //    loop around to check whether nextVer + 1 is now ready to converge!
        int prevInflight = atomic_fetch_sub(&barrierVer->inflightCount, 1);
        assert(prevInflight > 0);
        atomicallyVersionRelease(barrierVer);
        if (prevInflight != 1) {
            return;
        }
    }
}

////////////////////////////////////////////////////////////
// Statement Insertion / Reuse:
////////////////////////////////////////////////////////////

Statement* dbInsertOrReuseStatement(Db* db, Clause* clause,
                                    long keepMs, VersionMap* vmap,
                                    bool isNonAtomicChild,
                                    const char* sourceFileName, int sourceLineNumber,
                                    MatchRef parentMatchRef, Destructor* destructor,
                                    Match* inheritDestructorsFromMatch,
                                    StatementRef* outReusedStatementRef) {
#define setReusedStatementRef(_ref) \
    if (outReusedStatementRef != NULL) { \
        *outReusedStatementRef = (_ref); \
    }

    Match* parentMatch = NULL;
    if (!matchRefIsNull(parentMatchRef)) {
        parentMatch = matchAcquire(db, parentMatchRef);
        if (parentMatch == NULL) {
            setReusedStatementRef(STATEMENT_REF_NULL);
            clauseFree(clause);
            return NULL;
        }

        pthread_mutex_lock(&parentMatch->childStatementsMutex);
        if (atomic_load_explicit(&parentMatch->slotState, memory_order_relaxed) != MATCH_SLOT_LIVE) {
            pthread_mutex_unlock(&parentMatch->childStatementsMutex);
            matchRelease(db, parentMatch);
            setReusedStatementRef(STATEMENT_REF_NULL);
            clauseFree(clause);
            return NULL;
        }
    }

    // Hold 1 inflightCount on vmap across insertion + reaction discovery so
    // no version in vmap can converge before all reactions are queued.
    versionMapInflightIncr(vmap);

    // Provisionally create a new Statement (takes ownership of `clause`).
    StatementRef ref = statementNew(db, clause, keepMs, vmap,
                                    sourceFileName, sourceLineNumber,
                                    parentMatchRef, destructor,
                                    parentMatch, inheritDestructorsFromMatch);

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
            // Clause already present in trie; try to reuse existing Statement.
            StatementRef existingRefs[10];
            int existingRefsCount =
                trieLookupLiteral(oldClauseToStatementRef, clause,
                                  (uint64_t*)existingRefs,
                                  sizeof(existingRefs)/sizeof(existingRefs[0]));
            Statement* stmt;
            if (existingRefsCount == 1 && (stmt = statementAcquire(db, existingRefs[0]))) {
                bool isNewVmap = false;
                if (statementAddDetail(db, stmt, parentMatchRef, vmap, keepMs,
                                       sourceFileName, sourceLineNumber,
                                       destructor, parentMatch,
                                       inheritDestructorsFromMatch,
                                       &isNewVmap)) {
                    if (parentMatch != NULL) {
                        matchAddChildStatement(db, parentMatch, existingRefs[0], isNonAtomicChild);
                        pthread_mutex_unlock(&parentMatch->childStatementsMutex);
                        matchRelease(db, parentMatch);
                        parentMatch = NULL;
                    }

                    // Trigger reactions if this VersionMap is new on the reused statement!
                    if (isNewVmap && db->onInsert != NULL) {
                        db->onInsert(existingRefs[0], vmap, oldClauseToStatementRef);
                    }

                    statementRelease(db, stmt);
                    epochReset();
                    epochEnd();

                    // Destroy unused provisional statement.
                    Statement* newStmt = statementAcquire(db, ref);
                    pthread_mutex_lock(&newStmt->detailsMutex);
                    for (int i = 0; i < newStmt->detailsLen; i++) {
                        statementDetailDestroy(&newStmt->details[i]);
                    }
                    newStmt->detailsLen = 0;
                    pthread_mutex_lock(&newStmt->lifecycleMutex);
                    atomic_store(&newStmt->parentCount, 0);
                    newStmt->removing = true;
                    pthread_mutex_unlock(&newStmt->lifecycleMutex);
                    pthread_mutex_unlock(&newStmt->detailsMutex);
                    statementRemoveSelf(db, newStmt, false);
                    statementRelease(db, newStmt);

                    versionMapInflightDecr(db, vmap);
                    setReusedStatementRef(existingRefs[0]);
                    return NULL;
                } else {
                    statementRelease(db, stmt);
                    // Could be because existing stmt is removing OR vmap was concurrently reaped.
                    if (!versionMapNotSuperseded(vmap)) {
                        epochReset();
                        epochEnd();
                        Statement* newStmt = statementAcquire(db, ref);
                        pthread_mutex_lock(&newStmt->detailsMutex);
                        for (int i = 0; i < newStmt->detailsLen; i++) {
                            statementDetailDestroy(&newStmt->details[i]);
                        }
                        newStmt->detailsLen = 0;
                        pthread_mutex_lock(&newStmt->lifecycleMutex);
                        atomic_store(&newStmt->parentCount, 0);
                        newStmt->removing = true;
                        pthread_mutex_unlock(&newStmt->lifecycleMutex);
                        pthread_mutex_unlock(&newStmt->detailsMutex);
                        statementRemoveSelf(db, newStmt, false);
                        statementRelease(db, newStmt);
                        if (parentMatch != NULL) {
                            pthread_mutex_unlock(&parentMatch->childStatementsMutex);
                            matchRelease(db, parentMatch);
                        }
                        versionMapInflightDecr(db, vmap);
                        setReusedStatementRef(STATEMENT_REF_NULL);
                        return NULL;
                    }
                    continue; // Retry.
                }
            } else if (existingRefsCount > 1) {
                fprintf(stderr, "dbInsertOrReuseStatement: FATAL: "
                        "More than 1 statement with same clause.\n");
                exit(1);
            } else {
                continue;
            }
        }
    } while (newClauseToStatementRef == oldClauseToStatementRef ||
             !atomic_compare_exchange_weak(&db->clauseToStatementRef,
                                           &oldClauseToStatementRef,
                                           newClauseToStatementRef));

    Statement* newStmt = statementAcquire(db, ref);
    assert(newStmt != NULL);

    // Register statement with vmap's AtomicallyVersions BEFORE onInsert so
    // concurrent Converge/Reap/LookaheadWake sees it.
    bool registered = dbRegisterStatementForVersionMap(db, ref, vmap);

    if (parentMatch != NULL) {
        if (registered) {
            matchAddChildStatement(db, parentMatch, ref, isNonAtomicChild);
        }
        pthread_mutex_unlock(&parentMatch->childStatementsMutex);
        matchRelease(db, parentMatch);
    }

    if (!registered) {
        // Version was concurrently reaped before registration; immediately remove.
        epochEnd();
        pthread_mutex_lock(&newStmt->detailsMutex);
        for (int i = 0; i < newStmt->detailsLen; i++) {
            statementDetailDestroy(&newStmt->details[i]);
        }
        newStmt->detailsLen = 0;
        statementMaybeTriggerRemovalUnlock(db, newStmt, 0, NULL, true);
        statementRelease(db, newStmt);
        versionMapInflightDecr(db, vmap);
        setReusedStatementRef(STATEMENT_REF_NULL);
        return NULL;
    }

    // Still inside the epoch, so oldClauseToStatementRef remains valid
    // and immutable for reaction discovery.
    if (db->onInsert != NULL) {
        db->onInsert(ref, vmap, oldClauseToStatementRef);
    }
    epochEnd();

    versionMapInflightDecr(db, vmap);

    setReusedStatementRef(STATEMENT_REF_NULL);
    return newStmt;

#undef setReusedStatementRef
}

////////////////////////////////////////////////////////////
// Match Spawning & Pinning:
////////////////////////////////////////////////////////////

static bool matchMatchesParents(const Match* m, int nParents, const StatementRef parents[]) {
    if (m->nParents != nParents) { return false; }
    for (int i = 0; i < nParents; i++) {
        if (m->parents[i].val != parents[i].val) { return false; }
    }
    return true;
}

Match* dbInsertOrPinMatch(Db* db, int nParents, StatementRef parents[],
                          VersionMap* vmap, VersionMap* inflightVmap,
                          WhenKind whenKind, int workerThreadIndex,
                          bool* outDidPin) {
    assert(nParents >= 1 && nParents <= 2);
    if (outDidPin) { *outDidPin = false; }

    // Superseded check before acquiring parent locks.
    if (whenKind == WHEN_CONVERGED) {
        if (!versionMapIsCurrent(vmap)) {
            return NULL;
        }
    } else {
        if (!versionMapNotSuperseded(vmap)) {
            return NULL;
        }
    }

    // Acquire parent statements and lock their childMatchesMutex in canonical
    // pointer order (deduplicating if parents[0] == parents[1]) to avoid deadlocks.
    Statement* parentStatements[2] = { NULL, NULL };
    Statement* lockedStmts[2] = { NULL, NULL };
    int nLocked = 0;
    bool failed = false;

    for (int i = 0; i < nParents; i++) {
        parentStatements[i] = statementAcquire(db, parents[i]);
        if (parentStatements[i] == NULL) {
            failed = true;
            goto cleanup_locks;
        }
    }

    if (nParents == 1 || parentStatements[0] == parentStatements[1]) {
        lockedStmts[nLocked++] = parentStatements[0];
    } else if (parentStatements[0] < parentStatements[1]) {
        lockedStmts[0] = parentStatements[0];
        lockedStmts[1] = parentStatements[1];
        nLocked = 2;
    } else {
        lockedStmts[0] = parentStatements[1];
        lockedStmts[1] = parentStatements[0];
        nLocked = 2;
    }

    for (int i = 0; i < nLocked; i++) {
        pthread_mutex_lock(&lockedStmts[i]->childMatchesMutex);
        if (lockedStmts[i]->childMatches == NULL) {
            failed = true;
            goto cleanup_locks;
        }
    }

    // Check if a live Match already exists for (parents[0..nParents-1]) in
    // parents[0]->childMatches (enforces UniqueLiveMatches).
    Match* existingMatch = NULL;
    ListOfEdgeTo* cm = parentStatements[0]->childMatches;
    for (size_t i = 0; i < cm->nEdges; i++) {
        MatchRef candRef = { .val = cm->edges[i] };
        Match* cand = matchAcquire(db, candRef);
        if (cand == NULL) { continue; }
        if (matchIsAlive(cand) && matchMatchesParents(cand, nParents, parents)) {
            existingMatch = cand;
            break;
        }
        matchRelease(db, cand);
    }

    if (existingMatch != NULL) {
        if (whenKind == WHEN_CONVERGED) {
            // Converged matches do not pin; UniqueLiveMatches forbids duplicate.
            matchRelease(db, existingMatch);
            failed = true;
            goto cleanup_locks;
        }

        // PinOrQueueMatch!
        pthread_mutex_lock(&existingMatch->childStatementsMutex);
        if (atomic_load_explicit(&existingMatch->slotState, memory_order_relaxed) != MATCH_SLOT_LIVE) {
            // Existing match is dying; abort (or treat as failed).
            pthread_mutex_unlock(&existingMatch->childStatementsMutex);
            matchRelease(db, existingMatch);
            failed = true;
            goto cleanup_locks;
        }

        if (matchHasVmapLocked(existingMatch, vmap) ||
            matchHasPendingPinLocked(existingMatch, vmap)) {
            // Already pinned or queued with this VersionMap -> no-op!
            pthread_mutex_unlock(&existingMatch->childStatementsMutex);
            matchRelease(db, existingMatch);
            failed = true; // Caller will release inflightVmap.
            goto cleanup_locks;
        }

        if (existingMatch->exec == NULL) {
            // Body finished: pin immediately and snapshot atomic child statements
            // to propagate outside locks!
            MatchRef existingRef = matchRef(db, existingMatch);
            if (!dbRegisterMatchForVersionMap(db, existingRef, vmap)) {
                pthread_mutex_unlock(&existingMatch->childStatementsMutex);
                matchRelease(db, existingMatch);
                failed = true;
                goto cleanup_locks;
            }
            arrput(existingMatch->vmaps, versionMapRef(vmap));

            int nAtomicChildren = 0;
            StatementRef* atomicChildren = matchSnapshotAtomicChildrenLocked(existingMatch, &nAtomicChildren);

            pthread_mutex_unlock(&existingMatch->childStatementsMutex);

            // Unlock parents before propagating to children!
            for (int i = nLocked - 1; i >= 0; i--) {
                pthread_mutex_unlock(&lockedStmts[i]->childMatchesMutex);
            }
            for (int i = 0; i < nParents; i++) {
                statementRelease(db, parentStatements[i]);
            }

            // Propagate pinVmap while still holding inflightVmap!
            matchPropagatePin(db, existingMatch, vmap, atomicChildren, nAtomicChildren);
            free(atomicChildren);
            matchRelease(db, existingMatch);

            // Now discharge inflightVmap!
            versionMapInflightDecr(db, inflightVmap);
            if (outDidPin) { *outDidPin = true; }
            return NULL;
        } else {
            // Body still running: queue in pendingPins!
            // pendingPins takes ownership of 1 inflightCount on vmap.
            // Note: for WHEN_NORMAL, inflightVmap == vmap; for WHEN_NONATOMIC,
            // inflightVmap is NULL, so increment vmap's inflightCount so DrainPendingPin
            // can symmetrically decrement it!
            if (inflightVmap == NULL && vmap != NULL) {
                versionMapInflightIncr(vmap);
            }
            arrput(existingMatch->exec->pendingPins, versionMapRef(vmap));
            pthread_mutex_unlock(&existingMatch->childStatementsMutex);
            matchRelease(db, existingMatch);

            for (int i = nLocked - 1; i >= 0; i--) {
                pthread_mutex_unlock(&lockedStmts[i]->childMatchesMutex);
            }
            for (int i = 0; i < nParents; i++) {
                statementRelease(db, parentStatements[i]);
            }

            if (outDidPin) { *outDidPin = true; }
            return NULL;
        }
    }

    // No existing live Match -> SpawnNewMatch!
    VersionMap* bodyVmap = (whenKind == WHEN_NONATOMIC) ? NULL : vmap;
    MatchRef ref = matchNew(db, workerThreadIndex, whenKind,
                            nParents, parents, bodyVmap, inflightVmap);
    Match* match = matchAcquire(db, ref);
    assert(match != NULL);

    // Register match in vmap's AtomicallyVersions BEFORE attaching to parents.
    if (!dbRegisterMatchForVersionMap(db, ref, vmap)) {
        // Version concurrently reaped; undo matchNew (release heldInflight refs
        // without decrementing so caller handles decrementing inflightVmap).
        for (ptrdiff_t i = 0; i < arrlen(match->exec->heldInflight); i++) {
            atomicallyVersionRelease(match->exec->heldInflight[i]);
        }
        arrfree(match->exec->heldInflight);
        for (int i = nLocked - 1; i >= 0; i--) {
            pthread_mutex_unlock(&lockedStmts[i]->childMatchesMutex);
        }
        for (int i = 0; i < nParents; i++) {
            statementRelease(db, parentStatements[i]);
        }
        matchRemoveSelf(db, match);
        matchRelease(db, match);
        return NULL;
    }

    pthread_mutex_lock(&match->childStatementsMutex);
    arrput(match->vmaps, versionMapRef(vmap));
    pthread_mutex_unlock(&match->childStatementsMutex);

    // Link match to parent statements and inherit their destructors.
    for (int i = 0; i < nParents; i++) {
        if (i == 0 || parentStatements[i] != parentStatements[0]) {
            statementAddChildMatch(db, parentStatements[i], ref);
        }
        matchInheritStatementDestructors(match, parentStatements[i]);
    }

    for (int i = nLocked - 1; i >= 0; i--) {
        pthread_mutex_unlock(&lockedStmts[i]->childMatchesMutex);
    }
    for (int i = 0; i < nParents; i++) {
        statementRelease(db, parentStatements[i]);
    }

    return match;

cleanup_locks:
    for (int i = nLocked - 1; i >= 0; i--) {
        if (lockedStmts[i] != NULL) {
            pthread_mutex_unlock(&lockedStmts[i]->childMatchesMutex);
        }
    }
    for (int i = 0; i < nParents; i++) {
        if (parentStatements[i] != NULL) {
            statementRelease(db, parentStatements[i]);
        }
    }
    return NULL;
}

void dbRetractStatements(Db* db, Clause* pattern) {
    StatementRef results[500];
    size_t maxResults = sizeof(results)/sizeof(results[0]);

    epochBegin();
    size_t nResults = trieLookup(db->clauseToStatementRef, pattern,
                                 (uint64_t*) results, maxResults);
    epochEnd();

    if (nResults == maxResults) {
        fprintf(stderr, "dbRetractStatements: Hit max results\n"); exit(1);
    }

    for (size_t i = 0; i < nResults; i++) {
        Statement* stmt = statementAcquire(db, results[i]);
        if (stmt != NULL) {
            statementDecrParentCountAndMaybeRemoveSelf(db, stmt);
            statementRelease(db, stmt);
        }
    }
}
