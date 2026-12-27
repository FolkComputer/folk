#include "trie.h"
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

static void setBindingName(EnvironmentBinding* binding, const char* name) {
    size_t len = strlen(name);
    assert(len <= sizeof(binding->name) - 1); // Need room for null terminator.
    memcpy(binding->name, name, len);
    binding->name[len] = '\0';
}

static void environmentFree(Jim_Interp* interp, Environment* env) {
    for (int i = 0; i < env->nBindings; i++) {
        Jim_FreeNewObj(interp, env->bindings[i].value);
    }
    free(env);
}

typedef enum {
    UNIFY_MATCH,
    UNIFY_NO_MATCH,
    // Returned if literal terms don't match between `pattern`
    // and `statement`.
    UNIFY_INVALID,
} UnifyResult;

// `env` must have `pattern->nTerms` entries. Caller is responsible for managing
// `env`'s lifetime, including cleanup on failure.
static UnifyResult clauseUnifyImpl(Jim_Interp *interp, Environment* env,
                                   Term* const* pattern, size_t nPattern,
                                   Term* const* statement, size_t nStatement,
                                   bool allowRestBinding) {
    for (int i = 0; i < nPattern; i++) {
        char patternVar[100] = {0};
        if (trieScanVariable(pattern[i], patternVar, sizeof(patternVar))) {
            if (patternVar[0] == '.' && patternVar[1] == '.' && patternVar[2] == '.') {
                if (!allowRestBinding) return UNIFY_NO_MATCH;

                // We found a /...rest/, so we'll 1. Unify the pattern and
                // statement suffixes, and 2. Capture everything else.

                // Get the name of the variable following the "...".
                const char* name = patternVar + 3;
                // Suffix is the part after the /...rest/ term.
                int suffixLen = nPattern - (i + 1);
                if (nStatement < i + suffixLen) return UNIFY_NO_MATCH; // Statement is too short.

                Term* const* patternSuffix = &pattern[i + 1];
                Term* const* statementSuffix = &statement[nStatement - suffixLen];
                UnifyResult retcode = clauseUnifyImpl(
                    interp, env,
                    patternSuffix, suffixLen,
                    statementSuffix, suffixLen,
                    false
                );
                if (retcode != UNIFY_MATCH) return retcode;

                // Now we'll capture everything that was left over.
                if (!trieVariableNameIsNonCapturing(name)) {
                    // Not `i + 1`, since we capture whatever is at the
                    // same position as `/...rest/` on the statement side.
                    int middleLen = nStatement - i - suffixLen;
                    EnvironmentBinding* binding = &env->bindings[env->nBindings++];
                    setBindingName(binding, name);
                    binding->value = middleLen > 0
                        ? termsToJimObj(interp, middleLen, &statement[i])
                        : Jim_NewListObj(interp, NULL, 0);
                }
                // We matched the prefix, suffix, and captured everything
                // in-between.
                return UNIFY_MATCH;
            } else {
                if (i >= nStatement) {
                    // Nothing more to bind to in the statement term.
                    return UNIFY_NO_MATCH;
                }

                if (!trieVariableNameIsNonCapturing(patternVar)) { // Don't capture /anything/, etc
                    EnvironmentBinding* binding = &env->bindings[env->nBindings++];
                    setBindingName(binding, patternVar);
                    binding->value = termToJimObj(interp, statement[i]);
                }
            }
        } else if (!(i < nStatement && termEq(pattern[i], statement[i]))) {
            return UNIFY_INVALID;
        }
    }

    // Lengths must match exactly, because if we got to this point,
    // it means there was no /...rest/ binding.
    if (nStatement == nPattern) {
        return UNIFY_MATCH;
    } else {
        return UNIFY_NO_MATCH;
    }
}

// This function lives in folk.c and not trie.c (where most
// Clause/matching logic lives) because it operates at the Tcl level,
// building up a mapping of strings to Tcl objects. Caller must free
// the returned Environment*.
Environment* clauseUnify(Jim_Interp* interp,
                         const Clause* pattern,
                         const Clause* statement) {
    Environment* env = malloc(sizeof(Environment) +
                              sizeof(EnvironmentBinding)*pattern->nTerms);
    env->nBindings = 0;

    UnifyResult retcode = clauseUnifyImpl(
        interp, env,
        pattern->terms, pattern->nTerms,
        statement->terms, statement->nTerms,
        true
    );
    switch (retcode) {
        case UNIFY_MATCH:
            return env;
        case UNIFY_NO_MATCH:
            environmentFree(interp, env);
            return NULL;
        case UNIFY_INVALID: {
            char* patternStr = clauseToString(pattern);
            char* statementStr = clauseToString(statement);
            fprintf(stderr, "clauseUnify: Warning: Unification of (%s) (%s) failed.\n",
                    patternStr, statementStr);
            free(patternStr);
            free(statementStr);

            environmentFree(interp, env);
            return NULL;
        }
    }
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

static void reactToNewStatement(StatementRef ref, const Trie* prevTrie);

int64_t _Atomic latestVersion = 0; // TODO: split by key?
// Note: returns an acquired statement that the caller should release.
Statement* HoldStatementGloballyAcquiring(const char *key, double version,
                                          Clause *clause, long keepMs, Destructor* destructor,
                                          const char *sourceFileName, int sourceLineNumber,
                                          Match* inheritDestructorsFromMatch) {
/* #ifdef TRACY_ENABLE */
/*     char *s = clauseToString(clause); */
/*     TracyCMessageFmt("hold: %.200s", s); free(s); */
/* #endif */

    StatementRef oldRef; Statement* newStmt;

    newStmt = dbHoldStatement(db, key, version,
                              clause, keepMs,
                              sourceFileName, sourceLineNumber,
                              destructor, inheritDestructorsFromMatch,
                              &oldRef);

    if (!statementRefIsNull(oldRef)) {
        Statement* stmt;
        if ((stmt = statementAcquire(db, oldRef))) {
            statementDecrParentCountAndMaybeRemoveSelf(db, stmt);
            statementRelease(db, stmt);
        }
    }

    return newStmt;
}
void HoldStatementGlobally(const char *key, double version,
                           Clause *clause, long keepMs, Destructor* destructor,
                           const char *sourceFileName, int sourceLineNumber) {
    Statement* stmt = HoldStatementGloballyAcquiring(key, version,
                                                     clause, keepMs, destructor,
                                                     sourceFileName, sourceLineNumber, NULL);
    if (stmt != NULL) {
        dbInflightDecr(db, stmt);
        statementRelease(db, stmt);
    }
}
static int HoldStatementGloballyFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 8 || argc == 9);

    const char* sourceFileName;
    long sourceLineNumber;
    sourceFileName = Jim_String(argv[6]);
    if (sourceFileName == NULL) { return JIM_ERR; }
    if (Jim_GetLong(interp, argv[7], &sourceLineNumber) == JIM_ERR) {
        return JIM_ERR;
    }

    const char *key = Jim_GetString(argv[1], NULL);
    double version; Jim_GetDouble(interp, argv[2], &version);
    Clause *clause = jimObjToClause(interp, argv[3]);
    long keepMs; Jim_GetLong(interp, argv[4], &keepMs);
    int destructorCodeLen;
    const char* destructorCode = Jim_GetString(argv[5], &destructorCodeLen);
    if (destructorCodeLen == 0) {
        destructorCode = NULL;
    }

    int retainResources = 0;
    if (argc == 9 && Jim_GetBoolean(interp, argv[8], &retainResources) != JIM_OK) {
        clauseFree(clause);
        return JIM_ERR;
    }
    Destructor* destructor = NULL;
    if (destructorCode != NULL) {
        destructor = destructorNew(destructorHelper, strdup(destructorCode));
        destructorRetain(destructor);
    }
    Statement* stmt = HoldStatementGloballyAcquiring(key, version,
        clause, keepMs, destructor, sourceFileName, sourceLineNumber,
        retainResources && self != NULL ? self->currentMatch : NULL);
    if (destructor != NULL) { destructorRelease(destructor); }
    if (stmt != NULL) {
        dbInflightDecr(db, stmt);
        statementRelease(db, stmt);
    }

    return (JIM_OK);
}


static StatementRef Say(Clause* clause, long keepMs,
                        AtomicallyVersion* const* atomicallyVersions,
                        int atomicallyVersionsCount,
                        const char *destructorCode,
                        const char *sourceFileName, int sourceLineNumber) {
    MatchRef parent;
    if (self->currentMatch) {
        parent = matchRef(db, self->currentMatch);

    } else {
        parent = MATCH_REF_NULL;
        char *s = clauseToString(clause);
        fprintf(stderr, "Warning: Creating Say without parent match (%.100s)\n",
                s);
        free(s);
    }

    Destructor* destructor = NULL;
    if (destructorCode != NULL) {
        destructor = destructorNew(destructorHelper, strdup(destructorCode));
        destructorRetain(destructor);
    }

    StatementRef reusedRef;
    Statement* stmt = dbInsertOrReuseStatement(db, clause,
                                    keepMs, atomicallyVersions, atomicallyVersionsCount,
                                    sourceFileName, sourceLineNumber,
                                    parent, destructor, NULL,
                                    &reusedRef);
    if (destructor != NULL) { destructorRelease(destructor); }

    if (stmt != NULL) {
        StatementRef ref = statementRef(db, stmt);

        dbInflightDecr(db, stmt);
        statementRelease(db, stmt);
        return ref;

    } else {
        return reusedRef;
    }
}

static int SayWithSourceFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc >= 7);
    Clause* clause = jimObjsToClause(argc - 6, argv + 6);
    AtomicallyVersion** atomicallyVersions = NULL;

    const char* sourceFileName;
    long sourceLineNumber;
    sourceFileName = Jim_String(argv[1]);
    if (sourceFileName == NULL) { goto err; }
    if (Jim_GetLong(interp, argv[2], &sourceLineNumber) == JIM_ERR) {
        goto err;
    }

    long keepMs;
    if (Jim_GetLong(interp, argv[3], &keepMs) == JIM_ERR) {
        goto err;
    }

    int atomicallyVersionsCount = Jim_ListLength(interp, argv[4]);
    atomicallyVersions = atomicallyVersionsCount == 0 ? NULL :
        malloc(sizeof(AtomicallyVersion*) * atomicallyVersionsCount);
    for (int i = 0; i < atomicallyVersionsCount; i++) {
        void* version = NULL;
        if (sscanf(Jim_String(Jim_ListGetIndex(interp, argv[4], i)),
                   "(AtomicallyVersion*) %p", &version) != 1 || version == NULL) {
            Jim_SetResultString(interp, "Invalid atomic version", -1);
            goto err;
        }
        atomicallyVersions[i] = version;
    }

    int destructorCodeLen;
    const char* destructorCode = Jim_GetString(argv[5], &destructorCodeLen);
    if (destructorCodeLen == 0) {
        destructorCode = NULL;
    }

    if (self->inSubscription) {
        Jim_SetResultString(interp, "Cannot call Say within Subscribe", -1);
        goto err;
    }

    StatementRef ref = Say(clause, keepMs, atomicallyVersions, atomicallyVersionsCount,
                           destructorCode, sourceFileName, (int) sourceLineNumber);
    free(atomicallyVersions);
    if (statementRefIsNull(ref)) {
        Jim_SetEmptyResult(interp);
    } else {
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "s%" PRIu32 ":%" PRId32, ref.idx, ref.gen);
        Jim_SetResultString(interp, buf, len);
    }
    return JIM_OK;

 err:
    free(atomicallyVersions);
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

static int __currentAtomicallyVersionFunc(Jim_Interp *interp, int argc, Jim_Obj *const *argv) {
    ENSURE(argc == 1);
    Jim_Obj* versionsList = Jim_NewListObj(interp, NULL, 0);
    int count = 0;
    AtomicallyVersion* const* versions = self->currentMatch == NULL ? NULL :
        matchAtomicallyVersions(self->currentMatch, &count);
    for (int i = 0; i < count; i++) {
        char ret[100];
        snprintf(ret, 100, "(AtomicallyVersion*) %p",
                 versions[i]);
        Jim_ListAppendElement(interp, versionsList, Jim_NewStringObj(interp, ret, -1));
    }
    Jim_SetResult(interp, versionsList);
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
    Jim_CreateCommand(interp, "HoldStatementGlobally!", HoldStatementGloballyFunc, NULL, NULL);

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

    Jim_CreateCommand(interp, "__currentAtomicallyVersion", __currentAtomicallyVersionFunc, NULL, NULL);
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
            Jim_FreeNewObj(interp, bodyObj);
            Jim_FreeNewObj(interp, envStackObj);
            return JIM_OK;
        }

        if (env->nBindings > 50) {
            fprintf(stderr, "runBlock: Too many bindings in env: %d\n",
                    env->nBindings);
            Jim_FreeNewObj(interp, bodyObj);
            Jim_FreeNewObj(interp, envStackObj);
            environmentFree(interp, env);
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

static void runWhenBlock(StatementRef whenRef, Clause* whenPattern, StatementRef stmtRef) {
    // Dereference refs. if any fail, then skip this work item.
    // Exception: stmtRef can be a null ref if and only if whenPattern
    // is {}.
    Statement* when = NULL;
    Statement* stmt = NULL;
    when = statementAcquire(db, whenRef);
    if (when == NULL) {
        if (!statementRefIsNull(stmtRef)) {
            stmt = statementAcquire(db, stmtRef);
            if (stmt != NULL) {
                dbInflightDecr(db, stmt);
                statementQueuedReactionsDecr(stmt);
                statementRelease(db, stmt);
            }
        }
        return;
    }

    if (!statementRefIsNull(stmtRef)) {
        stmt = statementAcquire(db, stmtRef);
        if (stmt == NULL) {
            dbInflightDecr(db, when);
            statementRelease(db, when);
            return;
        }
        statementQueuedReactionsDecr(stmt);
    }
    // Note that we have acquired `when` and `stmt` at this point, and
    // we hold them until Tcl evaluation terminates.

    // Now when is definitely non-null and stmt is non-null if
    // applicable.

    Clause* whenClause = statementClause(when);
    Clause* stmtClause = stmt == NULL ? whenPattern : statementClause(stmt);

    assert(whenClause->nTerms >= 5);
    const Term* body = whenClause->terms[whenClause->nTerms - 4];
    const Term* capturedEnvStack = whenClause->terms[whenClause->nTerms - 1];
    Jim_Obj* envStackObj = termToJimObj(interp, capturedEnvStack);

    // If the last frame in envStackObj is {__atomicallyKey KEY}, then
    // it's a metadata frame that is telling us to make a fresh
    // AtomicallyVersion on KEY, and we should consume that metadata
    // frame before attaching the match or evaluating Tcl. An optional third
    // element specifies the timeout in nanoseconds.
    //
    // If applicable, we need to create the fresh AtomicallyVersion
    // before Tcl starts evaluation, so we need to get the Atomically
    // for it here.
    //
    // (Why? Why not create the AtomicallyVersion inside Tcl, in the
    // evaluated block? If you do that, then there is a risk that
    // during Tcl evaluation, parent statement(s) get destroyed ->
    // this match gets invalidated -> all its child statements fail to
    // attach, so 0 inflight children -> this match converges
    // immediately on Tcl evaluation completion, degenerately -> you
    // now have a degenerate empty AtomicallyVersion and probably see
    // a blink at the frontend. In contrast, when you create the
    // AtomicallyVersion before evaluation, with parent
    // childMatchesMutex held, 1. match will never make the
    // AtomicallyVersion at all if invalidated first, or 2. the match
    // will be preserved because it's already been made an Atomically
    // root.)
    Atomically* freshAtomically = NULL;
    int nFrames = Jim_ListLength(interp, envStackObj);
    Jim_Obj* metadata = nFrames > 0 ? Jim_ListGetIndex(interp, envStackObj, nFrames - 1) : NULL;
    int metadataLen = metadata == NULL ? 0 : Jim_ListLength(interp, metadata);
    if ((metadataLen == 2 || metadataLen == 3) &&
        strcmp(Jim_String(Jim_ListGetIndex(interp, metadata, 0)), "__atomicallyKey") == 0) {
        jim_wide timeout = 100000000; // 100ms unless When supplies -keep.
        if (metadataLen == 3) {
            Jim_GetWide(interp, Jim_ListGetIndex(interp, metadata, 2), &timeout);
        }
        freshAtomically = dbGetOrCreateAtomically(db,
            Jim_String(Jim_ListGetIndex(interp, metadata, 1)), timeout);
        Jim_Obj* lexicalEnv = Jim_NewListObj(interp, NULL, 0);
        for (int i = 0; i < nFrames - 1; i++) {
            Jim_ListAppendElement(interp, lexicalEnv, Jim_ListGetIndex(interp, envStackObj, i));
        }
        Jim_FreeNewObj(interp, envStackObj);
        envStackObj = lexicalEnv;
    }

    Match* match;
    if (stmt != NULL) {
        StatementRef parents[] = { whenRef, stmtRef };

        match = dbInsertMatch(db, 2, parents, freshAtomically, self->index);
    } else {
        StatementRef parents[] = { whenRef };
        match = dbInsertMatch(db, 1, parents, freshAtomically, self->index);
    }
    // We don't want to hang onto these inflight when running the
    // block. A successfully attached match already owns its inflight count.
    dbInflightDecr(db, when);
    dbInflightDecr(db, stmt);

    if (match == NULL) {
        Jim_FreeNewObj(interp, envStackObj);
        statementRelease(db, when);
        if (stmt != NULL) {
            statementRelease(db, stmt);
        }
        return;
    }
    workerBeginMatch(match);
    // make sure this is initialized
    self->inSubscription = false;

    int error = runBlock(whenPattern, stmtClause, body,
                         statementSourceFileName(when),
                         statementSourceLineNumber(when),
                         envStackObj);

    int atomicallyVersionsCount;
    AtomicallyVersion* const* atomicallyVersions =
        matchAtomicallyVersions(match, &atomicallyVersionsCount);
    for (int i = 0; i < atomicallyVersionsCount; i++) {
        dbAtomicallyVersionInflightDecr(db, atomicallyVersions[i]);
    }

    statementRelease(db, when);
    if (stmt != NULL) { statementRelease(db, stmt); }

    workerCompleteMatch();
    matchCompleted(match);
    matchRelease(db, match);

    if (error == JIM_ERR) {
        Jim_MakeErrorMessage(interp);
        const char *errorMessage = Jim_GetString(Jim_GetResult(interp), NULL);
        int bodyLen = termLen(body);
        if (bodyLen > 100) bodyLen = 100;
        fprintf(stderr, "Uncaught error running When (%.*s):\n  %s\n",
                bodyLen, termPtr(body), errorMessage);
        /* Jim_FreeInterp(interp); */
        /* exit(EXIT_FAILURE); */

    } else if (error == JIM_SIGNAL) {
        // FIXME: I think this is the only signal handler path that
        // actually runs mostly.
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

// Copies the whenPattern Clause and all terms so it can be owned (and
// freed) by the eventual handler of the block.
static void pushRunWhenBlock(StatementRef whenRef, Clause* whenPattern, StatementRef stmtRef) {
    // TODO: Ideally we wouldn't re-acquire.
    Statement* when = statementAcquire(db, whenRef);
    Statement* stmt = statementAcquire(db, stmtRef);
    if (when != NULL) {
        dbInflightIncr(when);
        statementRelease(db, when);
    }
    if (stmt != NULL) {
        dbInflightIncr(stmt);
        statementQueuedReactionsIncr(stmt);
        statementRelease(db, stmt);
    }

    appropriateWorkQueuePush((WorkQueueItem) {
       .op = RUN_WHEN,
       .runWhen = {
           .when = whenRef,
           .whenPattern = clauseDup(whenPattern),
           .stmt = stmtRef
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

// React to the addition of a new statement: fire any pertinent
// existing Whens & if the new statement is a When, then fire it with
// respect to any pertinent existing statements.
//
// Called inside the insertion epoch with prevTrie, the immutable trie
// snapshot immediately before this statement's CAS commit:
//   1. Thread A: Add to DB <Claim Omar is a person> (T0 -> T1)
//   2. Thread B: Add to DB <When /someone/ is a person { ... }> (T1 -> T2)
//   3. Thread A: React using prevTrie T0 -> does not see When
//   4. Thread B: React using prevTrie T1 -> finds Claim -> evals once
static void reactToNewStatement(StatementRef ref, const Trie* prevTrie) {
    // This is just to ensure clause validity.
    Statement* stmt = statementAcquire(db, ref);
    if (stmt == NULL) { return; }

    Clause* clause = statementClause(stmt);
    assert(clause != NULL);

    if (termEqString(clause->terms[0], "subscribe")) {
        // nothing to do, as subscribe is handled when events are
        // fired
        statementRelease(db, stmt);
        return;
    }

    if (clause->nTerms >= 5 &&
        termEqString(clause->terms[0], "when") &&
        termEqString(clause->terms[clause->nTerms - 3], "with") &&
        termEqString(clause->terms[clause->nTerms - 2], "environment")) {
        // Find the query pattern of the when:
        Clause* pattern = unwhenizeClause(clause);
        if (pattern->nTerms == 0) {
            // Empty pattern: When { ... }
            pushRunWhenBlock(ref, pattern, STATEMENT_REF_NULL);
            clauseFreeBorrowed(pattern);

        } else {
            // Scan the existing statement set for any
            // already-existing matching statements.
            ResultSet* existingMatchingStatements = dbQueryTrie(prevTrie, pattern);
            for (int i = 0; i < existingMatchingStatements->nResults; i++) {
                pushRunWhenBlock(ref, pattern,
                                 existingMatchingStatements->results[i]);
            }
            free(existingMatchingStatements);

            Clause* claimizedPattern = claimizeClause(pattern);
            if (claimizedPattern) {
                existingMatchingStatements = dbQueryTrie(prevTrie, claimizedPattern);
                for (int i = 0; i < existingMatchingStatements->nResults; i++) {
                    pushRunWhenBlock(ref, claimizedPattern,
                                     existingMatchingStatements->results[i]);
                }
                free(existingMatchingStatements);
            }

            // pattern and claimizedPattern don't allocate any new terms,
            // so just free the clause structs themselves.
            clauseFreeBorrowed(pattern);
            clauseFreeBorrowed(claimizedPattern);
        }
    }

    // Trigger any already-existing reactions to the addition of this
    // statement (look for Whens that are already in the database).
    {
        // the time is 3
        //   -> when the time is 3 /__lambda/ with environment /__env/
        Clause* whenizedClause = whenizeClause(clause);

        ResultSet* existingReactingWhens = dbQueryTrie(prevTrie, whenizedClause);
        /* trace("Adding stmt: existing reacting whens (%d)", */
        /*       existingReactingWhens->nResults); */
        for (int i = 0; i < existingReactingWhens->nResults; i++) {
            StatementRef whenRef = existingReactingWhens->results[i];
            // when the time is /t/ /__lambda/ with environment /__env/
            //   -> the time is /t/
            Statement* when = statementAcquire(db, whenRef);
            if (when) {
                Clause* whenPattern = unwhenizeClause(statementClause(when));

                pushRunWhenBlock(whenRef, whenPattern, ref);

                statementRelease(db, when);
                clauseFreeBorrowed(whenPattern); // doesn't own any terms.
            }
        }
        free(existingReactingWhens);

        clauseFreeBorrowed(whenizedClause); // doesn't own any terms.
    }
    if (clause->nTerms > 2 && termEqString(clause->terms[1], "claims")) {
        // Cut off `/x/ claims` from start of clause:
        //
        // /x/ claims the time is 3
        //   -> when the time is 3 /__lambda/ with environment /__env/
        Clause* unclaimizedClause = unclaimizeClause(clause);
        Clause* whenizedUnclaimizedClause = whenizeClause(unclaimizedClause);

        ResultSet* existingReactingWhens = dbQueryTrie(prevTrie, whenizedUnclaimizedClause);
        clauseFreeBorrowed(unclaimizedClause);
        clauseFreeBorrowed(whenizedUnclaimizedClause);

        for (int i = 0; i < existingReactingWhens->nResults; i++) {
            StatementRef whenRef = existingReactingWhens->results[i];
            // when the time is /t/ /__lambda/ with environment /__env/
            //   -> /someone/ claims the time is /t/
            Statement* when = statementAcquire(db, whenRef);
            if (when) {
                Clause* unwhenizedWhenPattern = unwhenizeClause(statementClause(when));
                Clause* claimizedUnwhenizedWhenPattern = claimizeClause(unwhenizedWhenPattern);

                pushRunWhenBlock(whenRef, claimizedUnwhenizedWhenPattern, ref);

                statementRelease(db, when);
                clauseFreeBorrowed(unwhenizedWhenPattern);
                clauseFreeBorrowed(claimizedUnwhenizedWhenPattern);
            }
        }
        free(existingReactingWhens);
    }
    statementRelease(db, stmt);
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
    if (whenAlive && stmtAlive) { return false; }

    Statement* when = statementAcquire(db, item.runWhen.when);
    if (when != NULL) {
        dbInflightDecr(db, when);
        statementRelease(db, when);
    }
    if (!statementRefIsNull(item.runWhen.stmt)) {
        Statement* stmt = statementAcquire(db, item.runWhen.stmt);
        if (stmt != NULL) {
            dbInflightDecr(db, stmt);
            statementQueuedReactionsDecr(stmt);
            statementRelease(db, stmt);
        }
    }
    clauseFree(item.runWhen.whenPattern);
    return true;
}

void runWorkItem(WorkQueueItem item) {
    if (item.op == ASSERT) {
        /* printf("Assert (%s)\n", clauseToString(item.assert.clause)); */

        Statement* stmt;
        stmt = dbInsertOrReuseStatement(db, item.assert.clause,
                                        0, NULL, 0,
                                        item.assert.sourceFileName,
                                        item.assert.sourceLineNumber,
                                        MATCH_REF_NULL, NULL, NULL,
                                        NULL);
        if (stmt != NULL) {
            dbInflightDecr(db, stmt);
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
        runWhenBlock(item.runWhen.when, item.runWhen.whenPattern, item.runWhen.stmt);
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
