#ifndef DB_H
#define DB_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "trie.h"

typedef struct Statement Statement;
typedef struct Match Match;
typedef struct Db Db;

typedef struct AtomicallyVersion AtomicallyVersion;
typedef struct Atomically Atomically;
typedef struct VersionMap VersionMap;

typedef enum WhenKind {
    WHEN_NORMAL = 0,
    WHEN_NONATOMIC = 1,
    WHEN_CONVERGED = 2
} WhenKind;

typedef struct Destructor Destructor;
Destructor* destructorNew(void (*fn)(void*), void* arg);
void destructorRetain(Destructor* d);
void destructorRelease(Destructor* d);
void destructorRun(Destructor* d);
// Keep the resources owned by these statements alive without keeping the
// statements themselves alive. The caller must hold an acquired reference to
// each statement during this call, but may release them afterward.
// Like destructorNew(), the returned destructor starts with rc=0; retain it
// before use and release it when done.
//
// The returned destructor is a bundle of statements' destructors.
// When you attach that bundle destructor to a statement, the
// statement unwraps it and retains each destructor inside it
// directly, once per distinct destructor, instead of retaining the
// bundle destructor itself.
Destructor* destructorNewFromStatementDestructors(Statement** statements, int count);

// Refs are _weak_ references, meaning that the thing they are
// pointing at may be invalid. A ref {0, 0} is always a null reference
// (to enforce this, we set aside idx = 0 to never be a usable slot
// and to always have gen = UINT32_MAX - 1). The null reference can be
// used as a return sentinel.

typedef union StatementRef {
    struct { int32_t gen; uint32_t idx; };
    uint64_t val;
} StatementRef;
#define STATEMENT_REF_NULL ((StatementRef) { .gen = 0, .idx = 0 })
#define statementRefIsNull(ref) ((ref).idx == 0)

typedef union MatchRef {
    struct { int32_t gen; uint32_t idx; };
    uint64_t val;
} MatchRef;
#define MATCH_REF_NULL ((MatchRef) { .gen = 0, .idx = 0 })
#define matchRefIsNull(ref) ((ref).idx == 0)

// VersionMap
// ----------

VersionMap* versionMapRef(VersionMap* map);
void versionMapDropRef(VersionMap* map);
VersionMap* versionMapSingleton(AtomicallyVersion* v);
bool versionMapEqual(const VersionMap* a, const VersionMap* b);
bool versionMapCompatible(const VersionMap* a, const VersionMap* b);
VersionMap* versionMapMerge(const VersionMap* a, const VersionMap* b);
bool versionMapIsCurrent(const VersionMap* map);
bool versionMapNotSuperseded(const VersionMap* map);
bool versionMapWithinLookahead(const VersionMap* map);
bool versionMapContains(const VersionMap* map, const AtomicallyVersion* v);
AtomicallyVersion* versionMapInnermost(const VersionMap* map);
AtomicallyVersion* versionMapFindAtomically(const VersionMap* map, const Atomically* a);
void versionMapInflightIncr(VersionMap* map);
void versionMapInflightDecr(Db* db, VersionMap* map);
VersionMap* versionMapNextVersions(Db* db, const VersionMap* map);

// Statement
// ---------

// The acquire function validates the ref and gives you a valid
// pointer, or NULL if the ref is invalid. It increments the
// statement's internal pointer counter so that it cannot be freed &
// its gen and clause remain immutable.
Statement* statementAcquire(Db* db, StatementRef ref);
void statementRelease(Db* db, Statement* stmt);
void matchInheritStatementDestructors(Match* match, Statement* stmt);

Statement* statementUnsafeGet(Db* db, StatementRef ref);

bool statementCheck(Db* db, StatementRef ref);
bool statementIsAlive(Db* db, StatementRef ref);

StatementRef statementRef(Db* db, Statement* stmt);

// Getters:
Clause* statementClause(Statement* stmt);
// Returns true iff at least one active detail on stmt has a VersionMap
// whose keys are all at latestConverged (including empty/unversioned).
bool statementAtomicallyHasConverged(Statement* stmt);
char* statementSourceFileName(Statement* stmt);
int statementSourceLineNumber(Statement* stmt);

// Copies the distinct VersionMaps currently supporting this statement into
// outMaps (up to maxMaps), retaining a ref on each. Caller must call
// versionMapDropRef on each returned element.
int statementSnapshotVersionMaps(Statement* stmt, VersionMap** outMaps, int maxMaps);

int statementIncompleteChildMatchesCount(Db* db, Statement* stmt);
void statementQueuedReactionsIncr(Statement* stmt);
void statementQueuedReactionsDecr(Statement* stmt);

void statementDecrParentCountAndMaybeRemoveSelf(Db* db, Statement* stmt);
void statementKeepExpired(Db* db, Statement* stmt, uint64_t keepGeneration);
void statementRemoveSelf(Db* db, Statement* stmt, bool doDeindex);

// Match
// -----

// The acquire function validates the ref and gives you a valid
// pointer, or NULL if the ref is invalid. It increments the match's
// internal pointer counter so that it cannot be freed & its gen
// remains immutable.
Match* matchAcquire(Db* db, MatchRef match);
void matchRelease(Db* db, Match* m);

bool matchCheck(Db* db, MatchRef ref);

WhenKind matchWhenKind(Match* m);
// Returns a retained reference to match's bodyVmap (may be NULL for empty).
// Caller must call versionMapDropRef.
VersionMap* matchBodyVersionMap(Match* m);

void matchAddDestructor(Match* m, Destructor* d);

bool matchIsAlive(Match* m);
void matchRemoveSelf(Db* db, Match* m);

MatchRef matchRef(Db* db, Match* m);

// Db
// --

typedef struct Clause Clause;

Db* dbNew(void);
const Trie* dbGetClauseToStatementRef(Db* db);

typedef struct ResultSet {
    size_t nResults;
    StatementRef results[];
} ResultSet;
#define SIZEOF_RESULTSET(NRESULTS) (sizeof(ResultSet) + (NRESULTS)*sizeof(Statement*))
// You're querying a snapshot of whatever statements happened to be in
// the trie in the moment. The StatementRefs in it may already be
// invalid by the time dbQuery returns.
//
// Caller must free the returned ResultSet*.
ResultSet* dbQuery(Db* db, Clause* pattern);
// Query an already-pinned immutable trie snapshot (caller must be in an epoch).
ResultSet* dbQueryTrie(const Trie* trie, Clause* pattern);

typedef void (*DbOnInsertFn)(StatementRef ref, VersionMap* vmap, const Trie* prevTrie);
typedef void (*DbOnConvergedFn)(StatementRef* stmts, int nStmts, AtomicallyVersion* convergedVersion);
typedef void (*DbOnLookaheadWakeFn)(StatementRef* stmts, int nStmts, AtomicallyVersion* wakeVersion);
void dbSetOnInsertCallback(Db* db, DbOnInsertFn onInsert);
void dbSetOnConvergedCallback(Db* db, DbOnConvergedFn onConverged);
void dbSetOnLookaheadWakeCallback(Db* db, DbOnLookaheadWakeFn onLookaheadWake);

// Resolve or create an Atomically sequence by key.
Atomically* dbGetOrCreateAtomically(Db* db, const char* key);

// Allocate a fresh -init version on `atomically`.
// - If `isDetached` or `curMatch == NULL`: clears sequence owner to NULL.
// - If scoped (`!isDetached && curMatch != NULL`) and `atomically` is NOT in
//   `curMatch->bodyVmap`: claims ownership for `curMatch` (auto-tombstoned on
//   `curMatch` unmatch unless taken over).
// - If scoped self-reset (`atomically` IS in `curMatch->bodyVmap`): preserves
//   the outer owner; drops (sets *outDropped = true, returns NULL) if a newer
//   -init or owner-death tombstone already exists (> curVer).
//
// Returns a retained Singleton VersionMap { atomically -> initVer } with
// inflightCount = 1 owned by the caller (caller must call
// versionMapInflightDecr after statement insertion or empty clear).
VersionMap* dbAcquireInitVersion(Db* db, Atomically* atomically,
                                 Match* curMatch, bool isDetached,
                                 bool* outDropped);

// Resolve the -next version (`curVer + 1`) for `atomically` given `match`.
// Returns a retained Singleton VersionMap { atomically -> nextVer }, or
// NULL if the -next is stale (already converged or owned by -init) and
// should be dropped. Records the version on `match` so inflightCount is
// held until match finishes.
VersionMap* dbAcquireNextVersion(Db* db, Atomically* atomically, Match* match,
                                 bool* outDropped, const char** outError);

int dbAtomicallyVersionInflightCount(AtomicallyVersion* atomicallyVersion);
int dbAtomicallyVersionNumber(AtomicallyVersion* atomicallyVersion);
const char* dbAtomicallyVersionKey(AtomicallyVersion* atomicallyVersion);
Atomically* dbAtomicallyVersionAtomically(AtomicallyVersion* atomicallyVersion);
int dbAtomicallyLatestConverged(Atomically* atomically);
// Returns true if this sequence key currently has an unconverged version in flight.
bool dbAtomicallyHasPending(Db* db, const char* key);

// Inserts a new statement or adds a new StatementDetails entry to an existing
// statement with the same clause. Takes ownership of `clause`.
//
// `vmap` is borrowed (NULL means empty/unversioned). `isNonAtomicChild` marks
// child statements emitted via `-nonatomically` so match pinning does not
// propagate versions to them.
//
// Returns an acquired Statement* if a brand new Statement was created (caller
// must call statementRelease), or NULL if reused or aborted.
// Sets *outReusedStatementRef when an existing statement was reused.
Statement* dbInsertOrReuseStatement(Db* db, Clause* clause,
                                    long keepMs, VersionMap* vmap,
                                    bool isNonAtomicChild,
                                    const char* sourceFileName, int sourceLineNumber,
                                    MatchRef parent, Destructor* destructor,
                                    Match* inheritDestructorsFromMatch,
                                    StatementRef* outReusedStatementRef);

// Either pins an existing live Match for `parents[0..nParents-1]` with `vmap`
// (setting *outDidPin = true and returning NULL) or spawns a new live Match
// (returning an acquired Match*, caller must release).
//
// Takes ownership of ONE inflightCount on `inflightVmap` (if non-NULL) in all
// cases EXCEPT when it returns NULL with *outDidPin == false (aborted/duplicate,
// in which case the caller must call versionMapInflightDecr(db, inflightVmap)).
Match* dbInsertOrPinMatch(Db* db, int nParents, StatementRef parents[],
                          VersionMap* vmap, VersionMap* inflightVmap,
                          WhenKind whenKind, int workerThreadIndex,
                          bool* outDidPin);

// Call when a Match finishes evaluating its Tcl body. Marks isCompleted = true,
// drains pendingPins (propagating to atomic child statements), discharges all
// held inflight counts, and removes the match if all its vmaps were reaped.
void dbFinishMatch(Db* db, Match* match);

void dbRetractStatements(Db* db, Clause* pattern);

// Remove this match's ownership of ref. Returns whether any edges were removed.
bool matchRetractStatement(Db* db, Match* match, StatementRef ref);

#endif
