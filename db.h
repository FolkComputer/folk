#ifndef DB_H
#define DB_H

#include <pthread.h>

#include "trie.h"

typedef struct Statement Statement;
typedef struct Match Match;
typedef struct Db Db;

typedef struct AtomicallyVersion AtomicallyVersion;
typedef struct Atomically Atomically;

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
// Borrowed immutable arrays, valid while the statement/match is acquired.
AtomicallyVersion* const* statementAtomicallyVersions(Statement* stmt, int* count);
bool statementAtomicallyHasConverged(Statement* stmt);
char* statementSourceFileName(Statement* stmt);
int statementSourceLineNumber(Statement* stmt);

int statementIncompleteChildMatchesCount(Db* db, Statement* stmt);
void statementQueuedReactionsIncr(Statement* stmt);
void statementQueuedReactionsDecr(Statement* stmt);

void statementAddDestructor(Statement* stmt, Destructor* d);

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

AtomicallyVersion* const* matchAtomicallyVersions(Match* m, int* count);

void matchAddDestructor(Match* m, Destructor* d);

bool matchIsAlive(Match* m);
void matchCompleted(Match* m);
void matchRemoveSelf(Db* db, Match* m);

MatchRef matchRef(Db* db, Match* m);

// Db
// --

typedef struct Clause Clause;

Db* dbNew();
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

typedef void (*DbOnInsertFn)(StatementRef ref, const Trie* prevTrie);
void dbSetOnInsertCallback(Db* db, DbOnInsertFn onInsert);

// Resolve the key before taking parent locks. Copies key if needed; the
// returned arena is owned by the DB and is never freed.
Atomically* dbGetOrCreateAtomically(Db* db, const char* key, int64_t timeout);

bool dbAtomicallyVersionHasConverged(AtomicallyVersion* atomicallyVersion);
int dbAtomicallyVersionInflightCount(AtomicallyVersion* atomicallyVersion);
int dbAtomicallyVersionNumber(AtomicallyVersion* atomicallyVersion);
const char* dbAtomicallyVersionKey(AtomicallyVersion* atomicallyVersion);

void dbInflightIncr(Statement* stmt);
void dbInflightDecr(Db* db, Statement* stmt);
void dbAtomicallyVersionInflightIncr(AtomicallyVersion* atomicallyVersion);
void dbAtomicallyVersionInflightDecr(Db* db, AtomicallyVersion* atomicallyVersion);

// Note: once you call this, ownership of `clause` transfers to the
// DB, which then becomes responsible for freeing it later.
//
// Pass a null MatchRef for `parent` if this is an assertion.
//
// The new Statement is returned acquired and needs to be released by
// the caller. The statement is already queryable when this returns,
// so we must install `destructor` and any destructors from
// `inheritDestructorsFromMatch` before that publication. Returns NULL
// if no new statement was created.
//
// atomicallyVersions is a set (no duplicate pointers); creation copies it.
// The caller retains destructor across this call. A new statement acquires
// its own reference before becoming visible to queries and child matches.
//
// inheritDestructorsFromMatch is an acquired match whose resources
// should be retained without making the new statement its child (used
// for independent Holds).
Statement* dbInsertOrReuseStatement(Db* db, Clause* clause,
                                    long keepMs, AtomicallyVersion* const* atomicallyVersions,
                                    int atomicallyVersionsCount,
                                    const char* sourceFileName, int sourceLineNumber,
                                    MatchRef parent, Destructor* destructor, Match* inheritDestructorsFromMatch,
                                    StatementRef* outReusedStatementRef);

// Call when you're about to begin a match (i.e., evaluating the body
// of a When) -- creates the Match object that you'll attach any
// emitted Statements to. The worker thread is stored with the Match
// so that the thread can be interrupted if the match is
// destroyed.
// 
// The new Match is returned acquired and needs to be released by the
// caller.
//
// On successful attachment:
// Inherit the union of the parents' versions, or replace them with a fresh
// pinned version if freshAtomically is non-NULL. The caller owns one inflight
// operation in every version and must decrement each when the match finishes.
Match* dbInsertMatch(Db* db, int nParents, StatementRef parents[],
                     Atomically* freshAtomically,
                     int workerThreadIndex);

void dbRetractStatements(Db* db, Clause* pattern);

// Remove this match's ownership of ref. Returns whether any edges were removed.
bool matchRetractStatement(Db* db, Match* match, StatementRef ref);

// If `version` is negative, then this statement will always stomp the
// previous version.
//
// Note: once you call this, ownership of `clause` transfers to the
// DB, which then becomes responsible for freeing it later.
//
// The new Statement is returned acquired and needs to be released by
// the caller. destructor and inheritDestructorsFromMatch attach resource ownership
// before publication; either may be NULL. Returns NULL if no new statement
// was created.
Statement* dbHoldStatement(Db* db,
                           const char* key, double version,
                           Clause* clause, long keepMs,
                           const char* sourceFileName, int sourceLineNumber,
                           Destructor* destructor, Match* inheritDestructorsFromMatch,
                           StatementRef* outOldStatement);
// owner is the canonical one-element Tcl list used by Hold!
size_t dbClearHolds(Db* db, const char* owner);
bool dbHoldHasQueuedReactions(Db* db, const char* key);

#endif
