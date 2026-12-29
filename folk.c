#define _GNU_SOURCE
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <signal.h>
#include <setjmp.h>
#include <sched.h>

#if __has_include ("tracy/TracyC.h")
#include "tracy/TracyC.h"
#endif

#include <jim.h>

#define STB_DS_IMPLEMENTATION
#include "vendor/stb_ds.h"

#include "epoch.h"
#include "db.h"
#include "common.h"
#include "sysmon.h"
#include "worker.h"
#include "output-redirection.h"

#define FATAL(...) do { dprintf(realStderr, __VA_ARGS__); exit(1); } while(0)
#define ENSURE(condition) do { \
    if (!(condition)) { \
        Jim_SetResultString(interp, "Expected " #condition, -1); \
        return JIM_ERR; \
    } \
} while (0)

#include "block-stats.h"

// These are used by dynamically-loaded Tcl-C modules, especially for
// error handling.
__thread Jim_Interp* interp = NULL;

__thread jmp_buf __onError;
// __onError can only be set once for one call into C; if it's already
// set and you try to set it again (maybe because you called a _Cmd
// wrapper directly), you shouldn't.
__thread bool __onErrorIsSet;

Db* db;

static Clause* jimObjsToClause(int objc, Jim_Obj *const *objv) {
    Clause* clause = clauseNew(objc);

    const char* str;
    int len;
    for (int i = 0; i < objc; i++) {
        str = Jim_GetString(objv[i], &len);
        clause->terms[i] = termNew(str, len);
    }
    return clause;
}
Clause* jimObjToClause(Jim_Interp* interp, Jim_Obj* obj) {
    int objc = Jim_ListLength(interp, obj);
    Clause* clause = clauseNew(objc);
    for (int i = 0; i < objc; i++) {
        Jim_Obj* termObj = Jim_ListGetIndex(interp, obj, i);
        int len; const char* s = Jim_GetString(termObj, &len);
        clause->terms[i] = termNew(s, len);
    }
    return clause;
}
static Jim_Obj* termToJimObj(Jim_Interp* interp, const Term* term) {
    return Jim_NewStringObj(interp, termPtr(term), termLen(term));
}
static Jim_Obj* termsToJimObj(Jim_Interp* interp, int nTerms, Term* const terms[]) {
    Jim_Obj* termObjs[nTerms];
    for (int i = 0; i < nTerms; i++) {
        termObjs[i] = termToJimObj(interp, terms[i]);
    }
    return Jim_NewListObj(interp, termObjs, nTerms);
}

static void destructorHelper(void* arg) {
    // Route through appropriateWorkQueuePush so worker-triggered
    // destructors run on the worker's local deque, while destructors
    // invoked from sysmon (which has self == NULL and no local work
    // queue) still go to the global queue.

    char* code = (char*) arg;

    appropriateWorkQueuePush((WorkQueueItem) {
            .op = EVAL,
            .eval = { .code = code }
        });
}

typedef struct EnvironmentBinding {
    char name[100];
    Jim_Obj* value;
} EnvironmentBinding;
typedef struct Environment {
    int nBindings;
    EnvironmentBinding bindings[];
} Environment;

// This function lives in folk.c and not trie.c (where most
// Clause/matching logic lives) because it operates at the Tcl level,
// building up a mapping of strings to Tcl objects. Caller must free
// the returned Environment*.
Environment* clauseUnify(Jim_Interp* interp, Clause* a, Clause* b) {
    Environment* env = malloc(sizeof(Environment) + sizeof(EnvironmentBinding)*a->nTerms);
    env->nBindings = 0;

    for (int i = 0; i < a->nTerms && i < b->nTerms; i++) {
        char aVarName[100] = {0}; char bVarName[100] = {0};
        if (trieScanVariable(a->terms[i], aVarName, sizeof(aVarName))) {
            if (aVarName[0] == '.' && aVarName[1] == '.' && aVarName[2] == '.') {
                EnvironmentBinding* binding = &env->bindings[env->nBindings++];
                memcpy(binding->name, aVarName + 3, sizeof(binding->name) - 3);
                binding->value = termsToJimObj(interp, b->nTerms - i, &b->terms[i]);
            } else if (!trieVariableNameIsNonCapturing(aVarName)) {
                EnvironmentBinding* binding = &env->bindings[env->nBindings++];
                memcpy(binding->name, aVarName, sizeof(binding->name));
                binding->value = termToJimObj(interp, b->terms[i]);
            }
        } else if (trieScanVariable(b->terms[i], bVarName, sizeof(bVarName))) {
            if (bVarName[0] == '.' && bVarName[1] == '.' && bVarName[2] == '.') {
                EnvironmentBinding* binding = &env->bindings[env->nBindings++];
                memcpy(binding->name, bVarName + 3, sizeof(binding->name) - 3);
                binding->value = termsToJimObj(interp, a->nTerms - i, &a->terms[i]);
            } else if (!trieVariableNameIsNonCapturing(bVarName)) {
                EnvironmentBinding* binding = &env->bindings[env->nBindings++];
                memcpy(binding->name, bVarName, sizeof(binding->name));
                binding->value = termToJimObj(interp, a->terms[i]);
            }
        } else if (!termEq(a->terms[i], b->terms[i])) {
            free(env);
            fprintf(stderr, "clauseUnify: Warning: Unification of (%s) (%s) failed.\n",
                    clauseToString(a), clauseToString(b));
            return NULL;
        }
    }
    return env;
}

// Assert! the time is 3
static int AssertFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    Clause* clause = jimObjsToClause(argc - 1, argv + 1);

    Jim_Obj* scriptObj = interp->evalFrame->scriptObj;
    const char* sourceFileName;
    int sourceLineNumber;
    if (Jim_ScriptGetSourceFileName(interp, scriptObj, &sourceFileName) != JIM_OK) {
        sourceFileName = "<unknown>";
    }
    if (Jim_ScriptGetSourceLineNumber(interp, scriptObj, &sourceLineNumber) != JIM_OK) {
        sourceLineNumber = -1;
    }

    appropriateWorkQueuePush((WorkQueueItem) {
       .op = ASSERT,
       .assert = {
           .clause = clause,
           .sourceFileName = strdup(sourceFileName),
           .sourceLineNumber = sourceLineNumber,
       }
    });

    return (JIM_OK);
}
bool parseStatementRef(Jim_Obj* obj, StatementRef* ref) {
    int length;
    const char* text = Jim_GetString(obj, &length);
    long long idx, gen;
    int consumed = -1;
    if (sscanf(text, "s%10lld:%11lld%n", &idx, &gen, &consumed) != 2 ||
        consumed != length ||
        idx <= 0 || idx > UINT32_MAX || gen < 0 || gen > INT32_MAX) {
        return false;
    }

    *ref = (StatementRef) { .idx = idx, .gen = gen };
    return true;
}

// Retract! s123:0, or Retract! the time is /t/
static int RetractFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    StatementRef ref;
    if (argc == 2 && parseStatementRef(argv[1], &ref)) {
        Jim_SetResultBool(interp, matchRetractStatement(db, self->currentMatch, ref));
        return JIM_OK;
    }

    Clause* pattern = jimObjsToClause(argc - 1, argv + 1);

    appropriateWorkQueuePush((WorkQueueItem) {
       .op = RETRACT,
       .retract = { .pattern = pattern }
    });

    return (JIM_OK);
}

static void reactToNewStatement(StatementRef ref, VersionMap* newVmap, const Trie* prevTrie);
static void onConvergedCallback(StatementRef* stmts, int nStmts, AtomicallyVersion* convergedVersion);
static void onLookaheadWakeCallback(StatementRef* stmts, int nStmts, AtomicallyVersion* wakeVersion);

// Emits a sequenced -init statement (or empty clear when clause->nTerms == 0)
// on `key`. Takes ownership of `clause`. Returns an acquired Statement* (if a
// new statement was created) that the caller must release, or NULL.
Statement* InitStatementGloballyAcquiring(const char *key,
                                          Clause *clause, long keepMs, Destructor* destructor,
                                          const char *sourceFileName, int sourceLineNumber,
                                          Match* inheritDestructorsFromMatch) {
    Atomically* atomically = dbGetOrCreateAtomically(db, key);
    VersionMap* vmap = dbAcquireInitVersion(db, atomically, NULL, true, NULL);
    Statement* newStmt = NULL;

    if (clause->nTerms > 0) {
        StatementRef reusedRef;
        newStmt = dbInsertOrReuseStatement(db, clause, keepMs, vmap, true,
                                           sourceFileName, sourceLineNumber,
                                           MATCH_REF_NULL, destructor,
                                           inheritDestructorsFromMatch,
                                           &reusedRef);
    } else {
        clauseFree(clause);
    }

    versionMapInflightDecr(db, vmap);
    versionMapDropRef(vmap);
    return newStmt;
}
void InitStatementGlobally(const char *key,
                           Clause *clause, long keepMs, Destructor* destructor,
                           const char *sourceFileName, int sourceLineNumber) {
    Statement* stmt = InitStatementGloballyAcquiring(key, clause, keepMs, destructor,
                                                     sourceFileName, sourceLineNumber, NULL);
    if (stmt != NULL) {
        statementRelease(db, stmt);
    }
}

typedef enum SayAtomicMode {
    SAY_ATOMIC_INHERIT = 0,
    SAY_ATOMIC_NONATOMIC = 1,
    SAY_ATOMIC_INIT = 2,
    SAY_ATOMIC_INIT_DETACHED = 3,
    SAY_ATOMIC_NEXT = 4
} SayAtomicMode;

static int Say(Jim_Interp* interp, Clause* clause, long keepMs,
               SayAtomicMode atomicMode, const char* atomicKey,
               const char *destructorCode,
               const char *sourceFileName, int sourceLineNumber,
               StatementRef* outRef) {
    *outRef = STATEMENT_REF_NULL;

    Match* curMatch = self != NULL ? self->currentMatch : NULL;
    MatchRef parent = MATCH_REF_NULL;
    Match* inheritDestructorsFromMatch = NULL;
    VersionMap* vmap = NULL;
    bool isNonAtomicChild = false;
    bool releaseInitInflight = false;

    if (atomicMode == SAY_ATOMIC_INHERIT) {
        if (clause->nTerms == 0) {
            Jim_SetResultString(interp, "Empty clause requires -init or -next", -1);
            clauseFree(clause);
            return JIM_ERR;
        }
        if (curMatch != NULL) {
            if (matchWhenKind(curMatch) == WHEN_CONVERGED) {
                Jim_SetResultString(interp,
                    "Cannot call Claim/Wish/Say without -next, -init, or -nonatomically inside When -converged",
                    -1);
                clauseFree(clause);
                return JIM_ERR;
            }
            parent = matchRef(db, curMatch);
            vmap = matchBodyVersionMap(curMatch);
        } else {
            parent = MATCH_REF_NULL;
            vmap = NULL;
        }
    } else if (atomicMode == SAY_ATOMIC_NONATOMIC) {
        if (clause->nTerms == 0) {
            Jim_SetResultString(interp, "Empty clause requires -init or -next", -1);
            clauseFree(clause);
            return JIM_ERR;
        }
        parent = curMatch != NULL ? matchRef(db, curMatch) : MATCH_REF_NULL;
        vmap = NULL;
        isNonAtomicChild = true;
    } else if (atomicMode == SAY_ATOMIC_INIT || atomicMode == SAY_ATOMIC_INIT_DETACHED) {
        Atomically* targetAtomically = NULL;
        if (atomicKey != NULL && atomicKey[0] != '\0') {
            targetAtomically = dbGetOrCreateAtomically(db, atomicKey);
        } else {
            VersionMap* bodyVmap = curMatch != NULL ? matchBodyVersionMap(curMatch) : NULL;
            AtomicallyVersion* inner = versionMapInnermost(bodyVmap);
            if (inner != NULL) {
                targetAtomically = dbAtomicallyVersionAtomically(inner);
            } else {
                char defaultKey[256];
                snprintf(defaultKey, sizeof(defaultKey), "%s:%d",
                         sourceFileName != NULL ? sourceFileName : "<unknown>",
                         sourceLineNumber);
                targetAtomically = dbGetOrCreateAtomically(db, defaultKey);
            }
            versionMapDropRef(bodyVmap);
        }

        // If -keep is given on a non-empty -init, delayed keep removal on the
        // statement itself handles parent unmatch (don't immediately tombstone).
        bool isDetached = (atomicMode == SAY_ATOMIC_INIT_DETACHED) ||
                          (clause->nTerms > 0 && keepMs > 0);
        bool dropped = false;
        vmap = dbAcquireInitVersion(db, targetAtomically, curMatch, isDetached, &dropped);
        if (dropped) {
            clauseFree(clause);
            return JIM_OK;
        }
        releaseInitInflight = true;

        // If -keep is given inside a match for a non-empty statement, tie
        // lifecycle to parentMatch so removing the parent starts the keep
        // timer (while a newer converged version still reaps it immediately).
        if (clause->nTerms > 0 && keepMs > 0 && curMatch != NULL) {
            parent = matchRef(db, curMatch);
        } else {
            parent = MATCH_REF_NULL;
        }
        // Never propagate parentMatch's VersionMap onto an -init statement.
        isNonAtomicChild = true;
    } else if (atomicMode == SAY_ATOMIC_NEXT) {
        if (curMatch == NULL) {
            Jim_SetResultString(interp, "Cannot call Claim/Wish/Say -next outside a When match", -1);
            clauseFree(clause);
            return JIM_ERR;
        }
        Atomically* targetAtomically = NULL;
        if (atomicKey != NULL && atomicKey[0] != '\0') {
            targetAtomically = dbGetOrCreateAtomically(db, atomicKey);
        } else {
            VersionMap* bodyVmap = matchBodyVersionMap(curMatch);
            AtomicallyVersion* inner = versionMapInnermost(bodyVmap);
            if (inner == NULL) {
                versionMapDropRef(bodyVmap);
                Jim_SetResultString(interp,
                    "Claim/Wish/Say -next requires an enclosing atomic version or -key", -1);
                clauseFree(clause);
                return JIM_ERR;
            }
            targetAtomically = dbAtomicallyVersionAtomically(inner);
            versionMapDropRef(bodyVmap);
        }

        bool dropped = false;
        const char* errMsg = NULL;
        vmap = dbAcquireNextVersion(db, targetAtomically, curMatch, &dropped, &errMsg);
        if (errMsg != NULL) {
            Jim_SetResultString(interp, errMsg, -1);
            clauseFree(clause);
            return JIM_ERR;
        }
        if (dropped) {
            clauseFree(clause);
            return JIM_OK;
        }
        parent = MATCH_REF_NULL;
        isNonAtomicChild = true;
    }

    if (clause->nTerms == 0) {
        // Explicit empty clear: version has been allocated/claimed (isInit/isNext)
        // with 0 statements, so releasing its inflight will converge and reap
        // the previous version cleanly.
        clauseFree(clause);
        if (releaseInitInflight) {
            versionMapInflightDecr(db, vmap);
        }
        versionMapDropRef(vmap);
        return JIM_OK;
    }

    Destructor* destructor = NULL;
    if (destructorCode != NULL) {
        destructor = destructorNew(destructorHelper, strdup(destructorCode));
        destructorRetain(destructor);
    }

    StatementRef reusedRef;
    Statement* stmt = dbInsertOrReuseStatement(db, clause,
                                               keepMs, vmap, isNonAtomicChild,
                                               sourceFileName, sourceLineNumber,
                                               parent, destructor,
                                               inheritDestructorsFromMatch,
                                               &reusedRef);
    if (destructor != NULL) { destructorRelease(destructor); }

    if (releaseInitInflight) {
        versionMapInflightDecr(db, vmap);
    }
    versionMapDropRef(vmap);

    if (stmt != NULL) {
        *outRef = statementRef(db, stmt);
        statementRelease(db, stmt);
    } else {
        *outRef = reusedRef;
    }
    return JIM_OK;
}

static int SayWithSourceFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc >= 7);
    Clause* clause = jimObjsToClause(argc - 7, argv + 7);

    const char* sourceFileName = Jim_String(argv[1]);
    if (sourceFileName == NULL) { goto err; }

    long sourceLineNumber;
    if (Jim_GetLong(interp, argv[2], &sourceLineNumber) == JIM_ERR) {
        goto err;
    }

    long keepMs;
    if (Jim_GetLong(interp, argv[3], &keepMs) == JIM_ERR) {
        goto err;
    }

    const char* modeStr = Jim_String(argv[4]);
    SayAtomicMode atomicMode = SAY_ATOMIC_INHERIT;
    if (strcmp(modeStr, "inherit") == 0) {
        atomicMode = SAY_ATOMIC_INHERIT;
    } else if (strcmp(modeStr, "nonatomic") == 0) {
        atomicMode = SAY_ATOMIC_NONATOMIC;
    } else if (strcmp(modeStr, "init") == 0) {
        atomicMode = SAY_ATOMIC_INIT;
    } else if (strcmp(modeStr, "init-detached") == 0) {
        atomicMode = SAY_ATOMIC_INIT_DETACHED;
    } else if (strcmp(modeStr, "next") == 0) {
        atomicMode = SAY_ATOMIC_NEXT;
    } else {
        Jim_SetResultString(interp, "Invalid atomic mode in SayWithSource", -1);
        goto err;
    }

    const char* atomicKey = Jim_String(argv[5]);

    int destructorCodeLen;
    const char* destructorCode = Jim_GetString(argv[6], &destructorCodeLen);
    if (destructorCodeLen == 0) {
        destructorCode = NULL;
    }

    if (self->inSubscription &&
        atomicMode != SAY_ATOMIC_INIT &&
        atomicMode != SAY_ATOMIC_INIT_DETACHED) {
        Jim_SetResultString(interp, "Cannot call Say within Subscribe (use -init)", -1);
        goto err;
    }

    StatementRef ref;
    if (Say(interp, clause, keepMs, atomicMode, atomicKey,
            destructorCode, sourceFileName, (int) sourceLineNumber, &ref) != JIM_OK) {
        return JIM_ERR;
    }

    if (statementRefIsNull(ref)) {
        Jim_SetEmptyResult(interp);
    } else {
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "s%" PRIu32 ":%" PRId32, ref.idx, ref.gen);
        Jim_SetResultString(interp, buf, len);
    }
    return JIM_OK;

 err:
    clauseFree(clause);
    return JIM_ERR;
}

static int DestructorFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    if (self == NULL || self->currentMatch == NULL) {
        Jim_SetResultString(interp, "Cannot create destructor outside a match", -1);
        return JIM_ERR;
    }
    if (self->inSubscription) {
        Jim_SetResultString(interp, "Cannot create destructor in a subscribe block", -1);
        return JIM_ERR;
    }

    Destructor* d = destructorNew(destructorHelper,
                                  strdup(Jim_GetString(argv[1], NULL)));
    matchAddDestructor(self->currentMatch, d);
    return JIM_OK;
}

static void Notify(Clause* toNotify);
static int NotifyFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc >= 2);

    Clause* toNotify = jimObjsToClause(argc - 1, argv + 1);
    Notify(toNotify);

    clauseFree(toNotify);
    return JIM_OK;
}

extern int statementParentCount(Statement* stmt);
Jim_Obj* QuerySimple(bool isAtomically, Clause* pattern) {
    ResultSet* rs = dbQuery(db, pattern);

    Jim_Obj* ret = Jim_NewListObj(interp, NULL, 0);
    for (size_t i = 0; i < rs->nResults; i++) {
        Statement* result = statementAcquire(db, rs->results[i]);
        if (result == NULL) { continue; }

        // Atomic queries require every inherited version to have converged.
        if (isAtomically && !statementAtomicallyHasConverged(result)) {

            /* fprintf(stderr, "DISCARD %.100s\n", */
            /*         clauseToString(statementClause(result))); */
            statementRelease(db, result);
            continue;
        }

        Environment* env = clauseUnify(interp, pattern, statementClause(result));
        if (env == NULL) {
            statementRelease(db, result);
            continue;
        }

        Jim_Obj* envDict[(env->nBindings + 1) * 2];
        envDict[0] = Jim_NewStringObj(interp, "__ref", -1);
        char buf[100]; snprintf(buf, 100,  "s%d:%d", rs->results[i].idx, rs->results[i].gen);
        envDict[1] = Jim_NewStringObj(interp, buf, -1);

        for (int j = 0; j < env->nBindings; j++) {
            envDict[(j+1)*2] = Jim_NewStringObj(interp, env->bindings[j].name, -1);
            envDict[(j+1)*2+1] = env->bindings[j].value;
        }
        statementRelease(db, result);

        Jim_Obj *resultObj = Jim_NewDictObj(interp, envDict, (env->nBindings + 1) * 2);
        Jim_ListAppendElement(interp, ret, resultObj);

        free(env);
    }

    free(rs);
    return ret;
}

static int QuerySimpleFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc >= 3);

    int isAtomically;
    if (Jim_GetBoolean(interp, argv[1], &isAtomically) != JIM_OK) {
        return JIM_ERR;
    }

    Clause* pattern = jimObjsToClause(argc - 2, argv + 2);
/* #ifdef TRACY_ENABLE */
/*     char *s = clauseToString(pattern); */
/*     TracyCMessageFmt("query: %.200s", s); free(s); */
/* #endif */

    Jim_Obj *retObj = QuerySimple(isAtomically, pattern);
    clauseFree(pattern);
    
    Jim_SetResult(interp, retObj);
    return JIM_OK;
}

static int StatementAcquireFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);

    StatementRef ref;
    ENSURE(parseStatementRef(argv[1], &ref));

    if (statementAcquire(db, ref) == NULL) {
        Jim_SetResultString(interp, "Unable to acquire statement.", -1);
        return JIM_ERR;
    }
    return JIM_OK;
}
static int __statementIsAliveFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    StatementRef ref;
    Jim_SetResultBool(interp, parseStatementRef(argv[1], &ref) && statementIsAlive(db, ref));
    return JIM_OK;
}
static int StatementReleaseFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);

    StatementRef ref;
    ENSURE(parseStatementRef(argv[1], &ref));

    Statement* stmt = statementUnsafeGet(db, ref);
    ENSURE(stmt != NULL);
    statementRelease(db, stmt);
    return JIM_OK;
}
static int CurrentMatchInheritStatementDestructorsFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);

    if (self->currentMatch == NULL) {
        Jim_SetResultString(interp, "Cannot inherit statement destructors without a current match.", -1);
        return JIM_ERR;
    }

    StatementRef ref;
    ENSURE(parseStatementRef(argv[1], &ref));

    Statement* stmt = statementAcquire(db, ref);
    if (stmt == NULL) {
        Jim_SetResultString(interp, "Unable to acquire statement.", -1);
        return JIM_ERR;
    }

    matchInheritStatementDestructors(self->currentMatch, stmt);
    statementRelease(db, stmt);
    return JIM_OK;
}
static int __statementOfCurrentMatchSourceInfoFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 1);
    StatementRef stmtRef = STATEMENT_REF_NULL;
    mutexLock(&self->currentItemMutex);
    if (self->currentItem.op == RUN_WHEN) {
        stmtRef = self->currentItem.runWhen.stmt;
    }
    mutexUnlock(&self->currentItemMutex);

    if (statementRefIsNull(stmtRef)) {
        Jim_SetEmptyResult(interp);
        return JIM_OK;
    }

    Statement* stmt = statementAcquire(db, stmtRef);
    if (stmt == NULL) {
        Jim_SetEmptyResult(interp);
        return JIM_OK;
    }

    const char* fileName = statementSourceFileName(stmt);
    int lineNumber = statementSourceLineNumber(stmt);
    Jim_Obj* result[2] = {
        Jim_NewStringObj(interp, fileName ? fileName : "", -1),
        Jim_NewIntObj(interp, lineNumber),
    };
    Jim_SetResult(interp, Jim_NewListObj(interp, result, 2));

    statementRelease(db, stmt);
    return JIM_OK;
}

static int __scanVariableFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    char varName[100];
    int len; const char* s = Jim_GetString(argv[1], &len);
    Term* potentialVarTerm = termNew(s, len);
    if (trieScanVariable(potentialVarTerm, varName, 100)) {
        Jim_SetResultString(interp, varName, strlen(varName));
    } else {
        Jim_SetResultBool(interp, false);
    }
    free(potentialVarTerm);
    return JIM_OK;
}
static int __variableNameIsNonCapturingFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    Jim_SetResultBool(interp, trieVariableNameIsNonCapturing(Jim_String(argv[1])));
    return JIM_OK;
}
static int __startsWithDollarSignFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    Jim_SetResultBool(interp, Jim_String(argv[1])[0] == '$');
    return JIM_OK;
}
static int __currentMatchRefFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 1);
    if (self->currentMatch == NULL) {
        Jim_SetEmptyResult(interp);
        return JIM_OK;
    }

    MatchRef ref = matchRef(db, self->currentMatch);
    char ret[100]; snprintf(ret, 100, "m%u:%u", ref.idx, ref.gen);
    Jim_SetResultString(interp, ret, strlen(ret));
    return JIM_OK;
}
static int __currentWhenRefFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 1);
    StatementRef ref = STATEMENT_REF_NULL;
    mutexLock(&self->currentItemMutex);
    if (self->currentItem.op == RUN_WHEN) {
        ref = self->currentItem.runWhen.when;
    }
    mutexUnlock(&self->currentItemMutex);

    if (statementRefIsNull(ref)) {
        Jim_SetEmptyResult(interp);
    } else {
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "s%" PRIu32 ":%" PRId32, ref.idx, ref.gen);
        Jim_SetResultString(interp, buf, len);
    }
    return JIM_OK;
}
static int __statementIncompleteChildMatchesCountFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    StatementRef ref;
    ENSURE(parseStatementRef(argv[1], &ref));
    Statement* stmt = statementAcquire(db, ref);
    if (stmt == NULL) {
        Jim_SetResultInt(interp, 0);
        return JIM_OK;
    }
    Jim_SetResultInt(interp, statementIncompleteChildMatchesCount(db, stmt));
    statementRelease(db, stmt);
    return JIM_OK;
}
static int __whenOfCurrentMatchIncompleteChildMatchesCountFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 1);
    StatementRef whenRef = STATEMENT_REF_NULL;
    mutexLock(&self->currentItemMutex);
    if (self->currentItem.op == RUN_WHEN) {
        whenRef = self->currentItem.runWhen.when;
    }
    mutexUnlock(&self->currentItemMutex);

    if (statementRefIsNull(whenRef)) { return JIM_ERR; }

    Statement* when = statementAcquire(db, whenRef);
    if (when == NULL) {
        // This shouldn't happen?
        Jim_SetResultBool(interp, false);
        return JIM_OK;
    }

    Jim_SetResultInt(interp, statementIncompleteChildMatchesCount(db, when));

    statementRelease(db, when);
    return JIM_OK;
}
static int __isInSubscriptionFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    Jim_SetResultBool(interp, self->inSubscription);
    return JIM_OK;
}
static int __isTracyEnabledFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
#ifdef TRACY_ENABLE
    Jim_SetResultBool(interp, true);
#else
    Jim_SetResultBool(interp, false);
#endif
    return JIM_OK;
}
static int __dbFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    char ret[100]; snprintf(ret, 100, "(Db*) %p", db);
    Jim_SetResultString(interp, ret, strlen(ret));
    return JIM_OK;
}
static int __threadIdFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    Jim_SetResultInt(interp, self->index);
    return JIM_OK;
}

static int __atomicallyLatestConvergedFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    Atomically* a = dbGetOrCreateAtomically(db, Jim_String(argv[1]));
    Jim_SetResultInt(interp, dbAtomicallyLatestConverged(a));
    return JIM_OK;
}

static int setpgrpFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    int ret = setpgrp();
    if (ret != -1) {
        return JIM_OK;
    } else {
        Jim_SetResultString(interp, strerror(errno), -1);
        return JIM_ERR;
    }
}
static int exitFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 2);
    long exitCode; Jim_GetLong(interp, argv[1], &exitCode);

    // Use _exit to skip atexit handlers and avoid crashing threads
    // that are in non-cancellation-safe code (like dlopen).
    // Ignore SIGTRAP so pthread_cancel doesn't cause EXC_BREAKPOINT.
    fflush(stdout);
    fflush(stderr);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);
    signal(SIGTRAP, SIG_IGN);
    _exit(exitCode);

    return JIM_OK;
}

void __attribute__((noinline)) __attribute__((used)) magic_trace_stop_indicator() {
    asm volatile("" ::: "memory");
}
static int __magicTraceStopIndicatorFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    magic_trace_stop_indicator();
    return JIM_OK;
}

void interpBoot(void) {
    interp = Jim_CreateInterp();
    Jim_RegisterCoreCommands(interp);
    Jim_InitStaticExtensions(interp);

    outputRedirectionInterpSetup(interp);

    Jim_CreateCommand(interp, "Assert!", AssertFunc, NULL, NULL);
    Jim_CreateCommand(interp, "Retract!", RetractFunc, NULL, NULL);

    Jim_CreateCommand(interp, "NotifyImpl", NotifyFunc, NULL, NULL);

    Jim_CreateCommand(interp, "SayWithSource", SayWithSourceFunc, NULL, NULL);
    Jim_CreateCommand(interp, "Destructor", DestructorFunc, NULL, NULL);

    Jim_CreateCommand(interp, "QuerySimple!", QuerySimpleFunc, NULL, NULL);

    Jim_CreateCommand(interp, "StatementAcquire!", StatementAcquireFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__statementIsAlive", __statementIsAliveFunc, NULL, NULL);
    Jim_CreateCommand(interp, "StatementRelease!", StatementReleaseFunc, NULL, NULL);
    Jim_CreateCommand(interp, "CurrentMatchInheritStatementDestructors!", CurrentMatchInheritStatementDestructorsFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__statementOfCurrentMatchSourceInfo", __statementOfCurrentMatchSourceInfoFunc, NULL, NULL);

    Jim_CreateCommand(interp, "__scanVariable", __scanVariableFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__variableNameIsNonCapturing", __variableNameIsNonCapturingFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__startsWithDollarSign", __startsWithDollarSignFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__currentMatchRef", __currentMatchRefFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__currentWhenRef", __currentWhenRefFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__statementIncompleteChildMatchesCount", __statementIncompleteChildMatchesCountFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__whenOfCurrentMatchIncompleteChildMatchesCount", __whenOfCurrentMatchIncompleteChildMatchesCountFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__isInSubscription", __isInSubscriptionFunc, NULL, NULL);

    Jim_CreateCommand(interp, "__isTracyEnabled", __isTracyEnabledFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__blockRuntimeStats", __blockRuntimeStatsFunc, NULL, NULL);

    Jim_CreateCommand(interp, "__db", __dbFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__threadId", __threadIdFunc, NULL, NULL);

    Jim_CreateCommand(interp, "__atomicallyLatestConverged", __atomicallyLatestConvergedFunc, NULL, NULL);
    Jim_CreateCommand(interp, "__magicTraceStopIndicator", __magicTraceStopIndicatorFunc, NULL, NULL);

    Jim_CreateCommand(interp, "setpgrp", setpgrpFunc, NULL, NULL);
    Jim_CreateCommand(interp, "Exit!", exitFunc, NULL, NULL);

    if (Jim_EvalFile(interp, "prelude.tcl") == JIM_ERR) {
        Jim_MakeErrorMessage(interp);
        FATAL("prelude: %s\n", Jim_GetString(Jim_GetResult(interp), NULL));
    }
}
void eval(const char* code) {
    if (interp == NULL) { interpBoot(); }

    int error = Jim_Eval(interp, code);
    if (error == JIM_ERR) {
        Jim_MakeErrorMessage(interp);
        fprintf(stderr, "eval: %s\n", Jim_GetString(Jim_GetResult(interp), NULL));
        Jim_FreeInterp(interp);
        exit(EXIT_FAILURE);
    }
}

//////////////////////////////////////////////////////////
// Evaluator
//////////////////////////////////////////////////////////

// Takes ownership of unshared `envStackObj` (mutated and freed by runBlock).
static int runBlock(Clause* bodyPattern, Clause* toUnifyWith, const Term* body,
                    const char *sourceFileName, int sourceLineNumber,
                    Jim_Obj *envStackObj) {
    Jim_Obj *bodyObj = termToJimObj(interp, body);
    // Set the source info for the bodyObj:
    const char *ptr;
    if (Jim_ScriptGetSourceFileName(interp, bodyObj, &ptr) == JIM_ERR) {
        // HACK: We only set the source info if it's not already
        // there, because setting the source info destroys the
        // internal script representation and forces the code to be
        // reparsed (why??).
        Jim_SetSourceInfo(interp, bodyObj,
                          Jim_NewStringObj(interp, sourceFileName, -1),
                          sourceLineNumber, 0);
    }

    {
        // Figure out all the bound match variables by unifying when &
        // stmt:
        Environment* env = clauseUnify(interp, bodyPattern, toUnifyWith);
        if (env == NULL) {
            // Unification failed.
            Jim_DecrRefCount(interp, bodyObj);
            Jim_DecrRefCount(interp, envStackObj);
            return JIM_OK;
        }

        if (env->nBindings > 50) {
            fprintf(stderr, "runBlock: Too many bindings in env: %d\n",
                    env->nBindings);
            Jim_DecrRefCount(interp, bodyObj);
            Jim_DecrRefCount(interp, envStackObj);
            for (int i = 0; i < env->nBindings; i++) {
                Jim_DecrRefCount(interp, env->bindings[i].value);
            }
            free(env);
            return JIM_ERR;
        }

        Jim_Obj *objs[env->nBindings*2];
        for (int i = 0; i < env->nBindings; i++) {
            objs[i*2] = Jim_NewStringObj(interp, env->bindings[i].name, -1);
            objs[i*2 + 1] = env->bindings[i].value;
        }

        Jim_Obj *boundEnvObj = Jim_NewDictObj(interp, objs, env->nBindings*2);
        Jim_ListAppendElement(interp, envStackObj, boundEnvObj);

        free(env);
    }

    // Rule: you should never be holding a lock while doing a Tcl
    // evaluation.
    interp->signal_level++;
    int error;
    {
#ifdef TRACY_ENABLE
        char name[1000];
        int namesz = snprintf(name, 1000, "%s:%d",
                              sourceFileName, sourceLineNumber);
        uint64_t srcloc = ___tracy_alloc_srcloc(sourceLineNumber,
                                               sourceFileName, strlen(sourceFileName),
                                               name, namesz,
                                               0);
        TracyCZoneCtx ctx = ___tracy_emit_zone_begin_alloc(srcloc, 1);
#endif

        Jim_Obj *objv[] = {
            // TODO: pool this string?
            Jim_NewStringObj(interp, "evaluateBlock", -1),
            bodyObj,
            envStackObj
        };
        int64_t t0 = timestamp_get(CLOCK_MONOTONIC);
        error = Jim_EvalObjVector(interp, sizeof(objv)/sizeof(objv[0]), objv);
        blockStatsUpdate(sourceFileName, sourceLineNumber,
                         timestamp_get(CLOCK_MONOTONIC) - t0);

#ifdef TRACY_ENABLE
        ___tracy_emit_zone_end(ctx);
#endif
    }
    interp->signal_level--;

    return error;
}

static bool termEndsWith(const Term* t, const char* suffix) {
    size_t slen = strlen(suffix);
    int tlen = termLen(t);
    if ((size_t)tlen < slen) { return false; }
    const char* ptr = termPtr(t);
    if (memcmp(ptr + tlen - slen, suffix, slen) != 0) { return false; }
    return ((size_t)tlen == slen || ptr[tlen - slen - 1] == ' ');
}

static WhenKind whenClauseKind(const Clause* whenClause) {
    assert(whenClause->nTerms >= 5);
    const Term* envTerm = whenClause->terms[whenClause->nTerms - 1];
    if (termEndsWith(envTerm, "{__whenKind converged}")) {
        return WHEN_CONVERGED;
    }
    if (termEndsWith(envTerm, "{__whenKind nonatomic}")) {
        return WHEN_NONATOMIC;
    }
    return WHEN_NORMAL;
}

static void runWhenBlock(StatementRef whenRef, Clause* whenPattern, StatementRef stmtRef,
                         VersionMap* vmap, VersionMap* inflightVmap, WhenKind whenKind) {
    Statement* when = statementAcquire(db, whenRef);
    Statement* stmt = NULL;
    if (when == NULL) {
        if (!statementRefIsNull(stmtRef)) {
            stmt = statementAcquire(db, stmtRef);
            if (stmt != NULL) {
                statementQueuedReactionsDecr(stmt);
                statementRelease(db, stmt);
            }
        }
        versionMapInflightDecr(db, inflightVmap);
        versionMapDropRef(vmap);
        versionMapDropRef(inflightVmap);
        return;
    }

    if (!statementRefIsNull(stmtRef)) {
        stmt = statementAcquire(db, stmtRef);
        if (stmt == NULL) {
            versionMapInflightDecr(db, inflightVmap);
            versionMapDropRef(vmap);
            versionMapDropRef(inflightVmap);
            statementRelease(db, when);
            return;
        }
        statementQueuedReactionsDecr(stmt);
    }

    Clause* whenClause = statementClause(when);
    Clause* stmtClause = stmt == NULL ? whenPattern : statementClause(stmt);

    assert(whenClause->nTerms >= 5);
    const Term* body = whenClause->terms[whenClause->nTerms - 4];
    const Term* capturedEnvStack = whenClause->terms[whenClause->nTerms - 1];
    Jim_Obj* envStackObj = termToJimObj(interp, capturedEnvStack);

    // Strip trailing {__whenKind ...} metadata frame before evaluation.
    int nFrames = Jim_ListLength(interp, envStackObj);
    Jim_Obj* metadata = nFrames > 0 ? Jim_ListGetIndex(interp, envStackObj, nFrames - 1) : NULL;
    if (metadata != NULL && Jim_ListLength(interp, metadata) == 2 &&
        strcmp(Jim_String(Jim_ListGetIndex(interp, metadata, 0)), "__whenKind") == 0) {
        Jim_Obj* lexicalEnv = Jim_NewListObj(interp, NULL, 0);
        for (int i = 0; i < nFrames - 1; i++) {
            Jim_ListAppendElement(interp, lexicalEnv, Jim_ListGetIndex(interp, envStackObj, i));
        }
        Jim_DecrRefCount(interp, envStackObj);
        envStackObj = lexicalEnv;
    }

    bool didPin = false;
    Match* match;
    if (stmt != NULL) {
        StatementRef parents[] = { whenRef, stmtRef };
        match = dbInsertOrPinMatch(db, 2, parents, vmap, inflightVmap,
                                   whenKind, self->index, &didPin);
    } else {
        StatementRef parents[] = { whenRef };
        match = dbInsertOrPinMatch(db, 1, parents, vmap, inflightVmap,
                                   whenKind, self->index, &didPin);
    }

    if (match == NULL) {
        if (!didPin) {
            versionMapInflightDecr(db, inflightVmap);
        }
        versionMapDropRef(vmap);
        versionMapDropRef(inflightVmap);
        Jim_DecrRefCount(interp, envStackObj);
        statementRelease(db, when);
        if (stmt != NULL) {
            statementRelease(db, stmt);
        }
        return;
    }

    // match now owns inflightVmap's inflightCount and has its own refs.
    versionMapDropRef(vmap);
    versionMapDropRef(inflightVmap);

    workerBeginMatch(match);
    self->inSubscription = false;

    int error = runBlock(whenPattern, stmtClause, body,
                         statementSourceFileName(when),
                         statementSourceLineNumber(when),
                         envStackObj);

    statementRelease(db, when);
    if (stmt != NULL) { statementRelease(db, stmt); }

    workerCompleteMatch();
    dbFinishMatch(db, match);
    matchRelease(db, match);

    if (error == JIM_ERR) {
        Jim_MakeErrorMessage(interp);
        const char *errorMessage = Jim_GetString(Jim_GetResult(interp), NULL);
        int bodyLen = termLen(body);
        if (bodyLen > 100) bodyLen = 100;
        fprintf(stderr, "Uncaught error running When (%.*s):\n  %s\n",
                bodyLen, termPtr(body), errorMessage);

    } else if (error == JIM_SIGNAL) {
        interp->sigmask = 0;
        workerExit();
    }
}

// Caller is responsible for freeing passed in clauses
static void runSubscribeBlock(StatementRef subscribeRef, Clause* subscribePattern,
                              Clause* notifyClause) {
    Statement* subscribeStmt = statementAcquire(db, subscribeRef);
    if (subscribeStmt == NULL) {  return; }

    Clause* subscribeClause = statementClause(subscribeStmt);
    assert(subscribeClause->nTerms >= 5);

    self->inSubscription = true;

    // key x was pressed
    // -> subscribe key x was pressed /lambda/ with environment /capturedEnvStack/
    const Term* body = subscribeClause->terms[subscribeClause->nTerms - 4];
    const Term* capturedEnvStack = subscribeClause->terms[subscribeClause->nTerms - 1];
    Jim_Obj *envStackObj = termToJimObj(interp, capturedEnvStack);

    int error = runBlock(subscribePattern, notifyClause, body,
                         statementSourceFileName(subscribeStmt),
                         statementSourceLineNumber(subscribeStmt),
                         envStackObj);

    self->inSubscription = false;
    statementRelease(db, subscribeStmt);

    // TODO: Remove duplication of this error handling with
    // runWhenBlock.

    if (error == JIM_ERR) {
        Jim_MakeErrorMessage(interp);
        const char *errorMessage = Jim_GetString(Jim_GetResult(interp), NULL);
        int bodyLen = termLen(body);
        if (bodyLen > 100) bodyLen = 100;
        fprintf(stderr, "Fatal (uncaught) error running When (%.*s):\n  %s\n",
                bodyLen, termPtr(body), errorMessage);
        Jim_FreeInterp(interp);
        exit(EXIT_FAILURE);

    } else if (error == JIM_SIGNAL) {
        // FIXME: I think this is the only signal handler path that
        // actually runs mostly.
        interp->sigmask = 0;
        workerExit();
    }
}

// Dispatches a RUN_WHEN work item for (whenRef, stmtRef) with `mergedVmap`
// if permitted by whenKind, NotSuperseded, WithinLookahead, and IsCurrent.
static void dispatchWhenReaction(StatementRef whenRef, Clause* whenPattern,
                                 StatementRef stmtRef, VersionMap* mergedVmap,
                                 WhenKind whenKind, bool onlyConverged) {
    VersionMap* inflightVmap = NULL;
    if (whenKind == WHEN_CONVERGED) {
        if (!versionMapIsCurrent(mergedVmap)) {
            return;
        }
        // Hold inflight on (k, v+1) for every (k, v) in mergedVmap until this
        // When -converged body finishes (matches FolkAtomic.tla MatchInflightPairs).
        inflightVmap = versionMapNextVersions(db, mergedVmap);
        versionMapInflightIncr(inflightVmap);
    } else {
        if (onlyConverged) {
            return;
        }
        if (!versionMapNotSuperseded(mergedVmap) ||
            !versionMapWithinLookahead(mergedVmap)) {
            return;
        }
        if (whenKind == WHEN_NORMAL) {
            inflightVmap = versionMapRef(mergedVmap);
            versionMapInflightIncr(inflightVmap);
        } else {
            inflightVmap = NULL;
        }
    }

    if (!statementRefIsNull(stmtRef)) {
        Statement* stmt = statementAcquire(db, stmtRef);
        if (stmt != NULL) {
            statementQueuedReactionsIncr(stmt);
            statementRelease(db, stmt);
        }
    }

    appropriateWorkQueuePush((WorkQueueItem) {
       .op = RUN_WHEN,
       .runWhen = {
           .when = whenRef,
           .whenPattern = clauseDup(whenPattern),
           .stmt = stmtRef,
           .vmap = versionMapRef(mergedVmap),
           .inflightVmap = inflightVmap,
           .whenKind = whenKind
       }
    });
}

// Copies the clauses and all their terms so it can be owned (and
// freed) by the eventual handler of the block.
static void pushRunSubscriptionBlock(StatementRef subscribeRef, Clause* subscribePattern,
                              Clause* notifyClause) {
    appropriateWorkQueuePush((WorkQueueItem) {
       .op = RUN_SUBSCRIBE,
       .runSubscribe = {
            .subscribeRef = subscribeRef,
            .subscribePattern = clauseDup(subscribePattern),
            .notifyClause = clauseDup(notifyClause)
        }
    });
}

#define TERM_STATIC(str) ({ \
    static struct { int32_t len; char buf[sizeof(str)]; } _term = { \
        .len = sizeof(str) - 1, .buf = str \
    }; \
    (Term*)&_term; \
})

// Prepends `/someone/ claims` to `clause`. Returns NULL if `clause`
// shouldn't be claimized. Returns a new heap-allocated Clause* that
// must be freed by the caller.
Clause* claimizeClause(Clause* clause) {
    if (clause->nTerms > 2 &&
        (termEqString(clause->terms[1], "claims") ||
         termEqString(clause->terms[1], "wishes"))) {
        return NULL;
    }

    // the time is /t/ -> /someone/ claims the time is /t/
    Clause* ret = clauseNew(2 + clause->nTerms);
    ret->terms[0] = TERM_STATIC("/someone/"); ret->terms[1] = TERM_STATIC("claims");
    for (int i = 0; i < clause->nTerms; i++) {
        ret->terms[2 + i] = clause->terms[i];
    }
    return ret;
}
static Clause* unclaimizeClause(Clause* clause) {
    // Omar claims the time is 3
    //   -> the time is 3
    Clause* ret = clauseNew(clause->nTerms - 2);
    for (int i = 2; i < clause->nTerms; i++) {
        ret->terms[i - 2] = clause->terms[i];
    }
    return ret;
}
static Clause* whenizeClause(Clause* clause) {
    // the time is /t/
    //   -> when the time is /t/ /__lambda/ with environment /__env/
    Clause* ret = clauseNew(clause->nTerms + 5);
    ret->terms[0] = TERM_STATIC("when");
    for (int i = 0; i < clause->nTerms; i++) {
        ret->terms[1 + i] = clause->terms[i];
    }
    ret->terms[1 + clause->nTerms] = TERM_STATIC("/__lambda/");
    ret->terms[2 + clause->nTerms] = TERM_STATIC("with");
    ret->terms[3 + clause->nTerms] = TERM_STATIC("environment");
    ret->terms[4 + clause->nTerms] = TERM_STATIC("/__env/");
    return ret;
}
static Clause* unwhenizeClause(Clause* whenClause) {
    // when the time is /t/ /lambda/ with environment /env/
    //   -> the time is /t/
    Clause* ret = clauseNew(whenClause->nTerms - 5);
    for (int i = 1; i < whenClause->nTerms - 4; i++) {
        ret->terms[i - 1] = whenClause->terms[i];
    }
    return ret;
}
static Clause* subscriptionizeClause(Clause* notifyClause) {
    // key x was pressed
    // -> subscribe key x was pressed /lambda/ with environment /__env/
    Clause* ret = clauseNew(notifyClause->nTerms + 5);
    ret->terms[0] = TERM_STATIC("subscribe");
    for (int i = 0; i < notifyClause->nTerms; i++) {
        ret->terms[1 + i] = notifyClause->terms[i];
    }
    ret->terms[1 + notifyClause->nTerms] = TERM_STATIC("/__lambda/");
    ret->terms[2 + notifyClause->nTerms] = TERM_STATIC("with");
    ret->terms[3 + notifyClause->nTerms] = TERM_STATIC("environment");
    ret->terms[4 + notifyClause->nTerms] = TERM_STATIC("/__env/");
    return ret;
}
// currently the same as unwhenizeClause, but semantically different
static Clause* unsubscriptionizeClause(Clause* subscribeClause) {
    // subscribe the time is /t/ /lambda/ with environment /env/
    //        -> the time is /t/
    Clause* ret = clauseNew(subscribeClause->nTerms - 5);
    for (int i = 1; i < subscribeClause->nTerms - 4; i++) {
        ret->terms[i - 1] = subscribeClause->terms[i];
    }
    return ret;
}

#define MAX_STMT_VMAPS 64

static void dispatchAgainstStatement(StatementRef whenRef, Clause* whenPattern,
                                     VersionMap* whenVmap, WhenKind whenKind,
                                     StatementRef targetRef, bool onlyConverged) {
    Statement* target = statementAcquire(db, targetRef);
    if (target == NULL) { return; }
    VersionMap* targetVmaps[MAX_STMT_VMAPS];
    int nVmaps = statementSnapshotVersionMaps(target, targetVmaps, MAX_STMT_VMAPS);
    statementRelease(db, target);

    for (int i = 0; i < nVmaps; i++) {
        if (versionMapCompatible(whenVmap, targetVmaps[i])) {
            VersionMap* merged = versionMapMerge(whenVmap, targetVmaps[i]);
            dispatchWhenReaction(whenRef, whenPattern, targetRef, merged,
                                 whenKind, onlyConverged);
            versionMapDropRef(merged);
        }
        versionMapDropRef(targetVmaps[i]);
    }
}

static void dispatchAgainstWhen(StatementRef whenRef, StatementRef stmtRef,
                                VersionMap* stmtVmap, bool claimized,
                                bool onlyConverged) {
    Statement* when = statementAcquire(db, whenRef);
    if (when == NULL) { return; }

    Clause* whenClause = statementClause(when);
    WhenKind wk = whenClauseKind(whenClause);
    if (onlyConverged && wk != WHEN_CONVERGED) {
        statementRelease(db, when);
        return;
    }

    Clause* unwhenized = unwhenizeClause(whenClause);
    Clause* pattern = claimized ? claimizeClause(unwhenized) : unwhenized;

    VersionMap* whenVmaps[MAX_STMT_VMAPS];
    int nVmaps = statementSnapshotVersionMaps(when, whenVmaps, MAX_STMT_VMAPS);
    statementRelease(db, when);

    if (pattern != NULL) {
        for (int i = 0; i < nVmaps; i++) {
            if (versionMapCompatible(whenVmaps[i], stmtVmap)) {
                VersionMap* merged = versionMapMerge(whenVmaps[i], stmtVmap);
                dispatchWhenReaction(whenRef, pattern, stmtRef, merged,
                                     wk, onlyConverged);
                versionMapDropRef(merged);
            }
            versionMapDropRef(whenVmaps[i]);
        }
    } else {
        for (int i = 0; i < nVmaps; i++) {
            versionMapDropRef(whenVmaps[i]);
        }
    }

    if (claimized) {
        clauseFreeBorrowed(pattern);
    }
    clauseFreeBorrowed(unwhenized);
}

static void triggerReactionsForStatementVmap(StatementRef ref, VersionMap* vmap,
                                             const Trie* trie, bool onlyConverged) {
    Statement* stmt = statementAcquire(db, ref);
    if (stmt == NULL) { return; }

    Clause* clause = statementClause(stmt);
    assert(clause != NULL);

    if (termEqString(clause->terms[0], "subscribe")) {
        statementRelease(db, stmt);
        return;
    }

    if (clause->nTerms >= 5 &&
        termEqString(clause->terms[0], "when") &&
        termEqString(clause->terms[clause->nTerms - 3], "with") &&
        termEqString(clause->terms[clause->nTerms - 2], "environment")) {
        WhenKind wk = whenClauseKind(clause);
        if (!onlyConverged || wk == WHEN_CONVERGED) {
            Clause* pattern = unwhenizeClause(clause);
            if (pattern->nTerms == 0) {
                dispatchWhenReaction(ref, pattern, STATEMENT_REF_NULL, vmap, wk, onlyConverged);
                clauseFreeBorrowed(pattern);
            } else {
                ResultSet* existingMatchingStatements = dbQueryTrie(trie, pattern);
                for (size_t i = 0; i < existingMatchingStatements->nResults; i++) {
                    dispatchAgainstStatement(ref, pattern, vmap, wk,
                                             existingMatchingStatements->results[i],
                                             onlyConverged);
                }
                free(existingMatchingStatements);

                Clause* claimizedPattern = claimizeClause(pattern);
                if (claimizedPattern) {
                    existingMatchingStatements = dbQueryTrie(trie, claimizedPattern);
                    for (size_t i = 0; i < existingMatchingStatements->nResults; i++) {
                        dispatchAgainstStatement(ref, claimizedPattern, vmap, wk,
                                                 existingMatchingStatements->results[i],
                                                 onlyConverged);
                    }
                    free(existingMatchingStatements);
                }

                clauseFreeBorrowed(pattern);
                clauseFreeBorrowed(claimizedPattern);
            }
        }
    }

    {
        Clause* whenizedClause = whenizeClause(clause);
        ResultSet* existingReactingWhens = dbQueryTrie(trie, whenizedClause);
        for (size_t i = 0; i < existingReactingWhens->nResults; i++) {
            dispatchAgainstWhen(existingReactingWhens->results[i], ref, vmap,
                                false, onlyConverged);
        }
        free(existingReactingWhens);
        clauseFreeBorrowed(whenizedClause);
    }

    if (clause->nTerms > 2 && termEqString(clause->terms[1], "claims")) {
        Clause* unclaimizedClause = unclaimizeClause(clause);
        Clause* whenizedUnclaimizedClause = whenizeClause(unclaimizedClause);

        ResultSet* existingReactingWhens = dbQueryTrie(trie, whenizedUnclaimizedClause);
        clauseFreeBorrowed(unclaimizedClause);
        clauseFreeBorrowed(whenizedUnclaimizedClause);

        for (size_t i = 0; i < existingReactingWhens->nResults; i++) {
            dispatchAgainstWhen(existingReactingWhens->results[i], ref, vmap,
                                true, onlyConverged);
        }
        free(existingReactingWhens);
    }

    statementRelease(db, stmt);
}

static void reactToNewStatement(StatementRef ref, VersionMap* newVmap, const Trie* prevTrie) {
    triggerReactionsForStatementVmap(ref, newVmap, prevTrie, false);
}

static void onConvergedCallback(StatementRef* stmts, int nStmts, AtomicallyVersion* convergedVersion) {
    epochBegin();
    const Trie* trie = dbGetClauseToStatementRef(db);
    for (int i = 0; i < nStmts; i++) {
        Statement* stmt = statementAcquire(db, stmts[i]);
        if (stmt == NULL) { continue; }
        VersionMap* vmaps[MAX_STMT_VMAPS];
        int nVmaps = statementSnapshotVersionMaps(stmt, vmaps, MAX_STMT_VMAPS);
        statementRelease(db, stmt);

        for (int j = 0; j < nVmaps; j++) {
            if (versionMapContains(vmaps[j], convergedVersion)) {
                triggerReactionsForStatementVmap(stmts[i], vmaps[j], trie, true);
            }
            versionMapDropRef(vmaps[j]);
        }
    }
    epochEnd();
}

static void onLookaheadWakeCallback(StatementRef* stmts, int nStmts, AtomicallyVersion* wakeVersion) {
    epochBegin();
    const Trie* trie = dbGetClauseToStatementRef(db);
    for (int i = 0; i < nStmts; i++) {
        Statement* stmt = statementAcquire(db, stmts[i]);
        if (stmt == NULL) { continue; }
        VersionMap* vmaps[MAX_STMT_VMAPS];
        int nVmaps = statementSnapshotVersionMaps(stmt, vmaps, MAX_STMT_VMAPS);
        statementRelease(db, stmt);

        for (int j = 0; j < nVmaps; j++) {
            if (versionMapContains(vmaps[j], wakeVersion)) {
                triggerReactionsForStatementVmap(stmts[i], vmaps[j], trie, false);
            }
            versionMapDropRef(vmaps[j]);
        }
    }
    epochEnd();
}

static void Notify(Clause* toNotify) {
    // key x was pressed
    // -> subscribe key x was pressed /lambda/ with environment /__env/
    Clause* query = subscriptionizeClause(toNotify);
    ResultSet* rs = dbQuery(db, query);

    for (size_t i = 0; i < rs->nResults; i++) {
        Statement* subscription = statementAcquire(db, rs->results[i]);
        if (subscription == NULL) { continue; }

        Clause* subscriptionPattern = unsubscriptionizeClause(statementClause(subscription));

        pushRunSubscriptionBlock(rs->results[i], subscriptionPattern, toNotify);
        free(subscriptionPattern); // doesn't own any terms.

        statementRelease(db, subscription);
    }

    free(rs);
    free(query);
}

bool discardIfDeadRunWhen(WorkQueueItem item) {
    if (item.op != RUN_WHEN) { return false; }

    bool whenAlive = statementIsAlive(db, item.runWhen.when);
    bool stmtAlive = statementRefIsNull(item.runWhen.stmt) ||
        statementIsAlive(db, item.runWhen.stmt);
    bool vmapValid = item.runWhen.whenKind == WHEN_CONVERGED
        ? versionMapIsCurrent(item.runWhen.vmap)
        : versionMapNotSuperseded(item.runWhen.vmap);
    if (whenAlive && stmtAlive && vmapValid) { return false; }

    if (!statementRefIsNull(item.runWhen.stmt)) {
        Statement* stmt = statementAcquire(db, item.runWhen.stmt);
        if (stmt != NULL) {
            statementQueuedReactionsDecr(stmt);
            statementRelease(db, stmt);
        }
    }
    versionMapInflightDecr(db, item.runWhen.inflightVmap);
    versionMapDropRef(item.runWhen.vmap);
    versionMapDropRef(item.runWhen.inflightVmap);
    clauseFree(item.runWhen.whenPattern);
    return true;
}

void runWorkItem(WorkQueueItem item) {
    if (item.op == ASSERT) {
        /* printf("Assert (%s)\n", clauseToString(item.assert.clause)); */

        Statement* stmt;
        stmt = dbInsertOrReuseStatement(db, item.assert.clause,
                                        0, NULL, false,
                                        item.assert.sourceFileName,
                                        item.assert.sourceLineNumber,
                                        MATCH_REF_NULL, NULL, NULL,
                                        NULL);
        if (stmt != NULL) {
            statementRelease(db, stmt);
        }
        free(item.assert.sourceFileName);

    } else if (item.op == RETRACT) {
        /* printf("Retract (%s)\n", clauseToString(item.retract.pattern)); */

        dbRetractStatements(db, item.retract.pattern);
        clauseFree(item.retract.pattern);

    } else if (item.op == RUN_WHEN) {
        /* printf("  when: %d:%d; stmt: %d:%d\n", item.run.when.idx, item.run.when.gen, */
        /*        item.run.stmt.idx, item.run.stmt.gen); */
        runWhenBlock(item.runWhen.when, item.runWhen.whenPattern, item.runWhen.stmt,
                     item.runWhen.vmap, item.runWhen.inflightVmap, item.runWhen.whenKind);
        clauseFree(item.runWhen.whenPattern);

    } else if (item.op == RUN_SUBSCRIBE) {
        runSubscribeBlock(item.runSubscribe.subscribeRef, item.runSubscribe.subscribePattern,
                          item.runSubscribe.notifyClause);
        clauseFree(item.runSubscribe.subscribePattern);
        clauseFree(item.runSubscribe.notifyClause);

    } else if (item.op == EVAL) {
        // Used for destructors.
        char* code = item.eval.code;
        int error = Jim_Eval(interp, code);
        if (error == JIM_ERR) {
            Jim_MakeErrorMessage(interp);
            fprintf(stderr, "destructorHelper: (%s) -> (%s)\n",
                    code, Jim_String(Jim_GetResult(interp)));
        }
        free(code);

    } else {
        FATAL("runWorkItem: Unknown work item op: %d\n", item.op);
    }
}

void *webDebugAllocator(void *ptr, size_t size) {
    if (size == 0) {
        if (ptr == NULL) { return NULL; }

        // Check magic number before free
        if (ptr && *(uint32_t*)((char*)ptr - 4 - sizeof(size_t)) != 0xBABE) {
            // Magic number corruption detected
            fprintf(stderr, "debugAllocator: WARNING: Magic number corruption detected\n");
            return NULL;
        }
        size_t allocSize = *(size_t*)((char*)ptr - sizeof(size_t));
        self->_frees += allocSize;
        free((char*)ptr - 4 - sizeof(size_t));
        return NULL;
    }
    else if (ptr) {
        size_t oldSize = *(size_t*)((char*)ptr - sizeof(size_t));
        self->_frees += oldSize;
        void *newAlloc = realloc((char*)ptr - 4 - sizeof(size_t), size + 4 + sizeof(size_t)) + 4 + sizeof(size_t);
        *(size_t*)((char*)newAlloc - sizeof(size_t)) = size;
        self->_allocs += size;
        return newAlloc;
    }
    else {
        void *allocation = malloc(size + 4 + sizeof(size_t));
        if (allocation) {
            *(uint32_t*)allocation = 0xBABE;
            *(size_t*)((char*)allocation + 4) = size;
            self->_allocs += size;
            return (char*)allocation + 4 + sizeof(size_t);
        }
        return NULL;
    }
}
#ifdef TRACY_ENABLE
void *tracyDebugAllocator(void *ptr, size_t size) {
    if (size == 0) {
        TracyCFree(ptr);
        free(ptr);
        return NULL;
    }
    else if (ptr) {
        TracyCFree(ptr);
        void *nptr = realloc(ptr, size);
        TracyCAlloc(nptr, size);
        return nptr;
    }
    else {
        void *ptr = malloc(size);
        TracyCAlloc(ptr, size);
        return ptr;
    }
}
#endif

int main(int argc, char** argv) {
    // Do all setup.

    // Jim_Allocator = webDebugAllocator;

    outputRedirectionInit();

    workerInstallCancellationHandler();

    // Set up database.
    db = dbNew();
    dbSetOnInsertCallback(db, reactToNewStatement);
    dbSetOnConvergedCallback(db, onConvergedCallback);
    dbSetOnLookaheadWakeCallback(db, onLookaheadWakeCallback);

    workerInitQueues();
    blockStatsInit();

#ifdef __linux__
    // Count CPUs so we can set up the thread pool to align with the
    // available cores.
    cpu_set_t cs; CPU_ZERO(&cs);
    sched_getaffinity(0, sizeof(cs), &cs);
    int cpuCount = CPU_COUNT(&cs);
    // printf("main: CPU_COUNT = %d\n", cpuCount);
    assert(cpuCount >= 2);

    int cpuUsableCount = cpuCount - 1; // will exclude CPU 0 later.
#else
    // HACK: for macOS.
    int cpuUsableCount = 8;
#endif

    {
        // Spawn the sysmon thread, which isn't managed the same way
        // as worker threads, and which doesn't run a Folk
        // interpreter. It's just pure C. It's also guaranteed(?) to
        // not run more than every few milliseconds, so it's ok to let
        // it run on the free core.
        sysmonInit(cpuUsableCount > 5 ? 5 : cpuUsableCount);
        pthread_t sysmonTh;
        pthread_create(&sysmonTh, NULL, sysmonMain, NULL);
    }

#ifdef __linux__
    // Disable CPU 0 entirely; we will leave it to Linux. Goal:
    // exclude one CPU from Folk, so that Linux can still accept ssh
    // connections and stuff like that if Folk goes off the rails.
    CPU_CLR(0, &cs);
    sched_setaffinity(0, sizeof(cs), &cs);
#endif

    workerStartPool(cpuUsableCount);

    // We run the boot program in a fake context so that it can run
    // When/Claim/Wish right away _and_ is still running on the main
    // thread (so that on Apple platforms, it can set up the
    // windowing/GPU safely.)
    char *bootFile = argc == 1 ? "boot.folk" : argv[1];
    char code[1024];
    snprintf(code, sizeof(code),
             "apply {{} {set __envStack [list]; set this {%s}; source {%s}}}",
             bootFile, bootFile);
    eval(code);

    workerLoop();
}
