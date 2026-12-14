#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#include "trie.h"
#include "zicl-helpers.h"

const Trie* trieNew() {
    size_t size = sizeof(Trie);
    Trie* ret = (Trie*) calloc(size, 1);
    *ret = (Trie) {
        .key = Zicl_EmptyVal,
        .hasValue = false,
        .value = 0,
        .branchesCount = 0
    };
    return ret;
}

// This will return the original trie if the clause is already present
// in it.
static const Trie* trieAddImpl(const Trie* trie,
                               const TrieAllocator* alloc,
                               int32_t nTerms, const Zicl_Val terms[], uint64_t value) {
    if (nTerms == 0) {
        if (trie->hasValue) {
            // This clause is already present.
            return trie;
        }
        Trie* newTrie = alloc->alloc(SIZEOF_TRIE(trie->branchesCount));
        memcpy(newTrie, trie, SIZEOF_TRIE(trie->branchesCount));
        newTrie->value = value;
        newTrie->hasValue = true;
        alloc->retire((void *)trie);
        return newTrie;
    }
    Zicl_Val term = terms[0];

    // Is there an existing branch that already matches the first
    // term?
    int j;
    for (j = 0; j < trie->branchesCount; j++) {
        assert(trie->branches[j] != NULL);
        if (ziclEquals(trie->branches[j]->key, term)) {
            break;
        }
    }

    const Trie* addToBranch;
    Trie* newBranch = NULL;
    if (j == trie->branchesCount) {
        // Need to add a new branch.
        newBranch = alloc->alloc(SIZEOF_TRIE(0));
        Zicl_MakeCrossthread(term);
        newBranch->key = alloc->refValue(term);
        newBranch->value = 0;
        newBranch->hasValue = false;
        newBranch->branchesCount = 0;
        addToBranch = newBranch;
    } else {
        addToBranch = trie->branches[j];
    }

    const Trie* addedToBranch =
        trieAddImpl(addToBranch, alloc, nTerms - 1, terms + 1, value);
    if (addedToBranch == addToBranch) {
        // Subtrie was unchanged by the addition (meaning that the
        // clause is already in the trie). Return the original trie.
        if (newBranch != NULL) {
            alloc->retireValue(newBranch->key);
            alloc->retire(newBranch);
        }
        return trie;
    }

    // We'll need to allocate a new trie -- how many branches should
    // it have?
    int32_t newBranchesCount = trie->branchesCount;
    if (j == trie->branchesCount) { 
        // Need to add a new branch.
        newBranchesCount++;
    }

    Trie* newTrie = alloc->alloc(SIZEOF_TRIE(newBranchesCount));
    memcpy(newTrie, trie, SIZEOF_TRIE(trie->branchesCount));
    newTrie->branchesCount = newBranchesCount;
    newTrie->branches[j] = addedToBranch;
    alloc->retire((void *)trie);
    return newTrie;
}

// This will return the original trie if the clause is already present
// in it.
const Trie* trieAdd(const Trie* trie,
                    const TrieAllocator* alloc,
                    const Zicl_List* clause, uint64_t value) {
    /* fprintf(stderr, "trieAdd: (%s)\n", clauseToString(c)); */
    int nTerms = Zicl_ListLength(clause);
    const Zicl_Val* terms = Zicl_ListItems(clause);
    return trieAddImpl(trie, alloc, nTerms, terms, value);
}


bool trieScanVariable(Zicl_Val term, char* outVarName, int sizeOutVarName) {
    int len; const char *bytes = ziclGetString(term, &len);
    if (len < 2) { return false; }
    if (bytes[0] != '/') { return false; }
    if (bytes[len - 1] != '/') { return false; }

    int varLen = len - 2;
    if (varLen < 1 || varLen > sizeOutVarName) { return false; }

    for (int i = 0; i < varLen; i++) {
        if (bytes[1 + i] == ' ') {
            return false;
        }
        outVarName[i] = bytes[1 + i];
    }
    outVarName[varLen] = '\0';
    return true;
}
bool trieVariableNameIsNonCapturing(Zicl_Val varName) {
    const char *bytes = ziclString(varName);
    const char* nonCapturingVarNames[] = {
        "someone", "something", "anyone", "anything", "any"
    };
    for (int i = 0; i < sizeof(nonCapturingVarNames)/sizeof(nonCapturingVarNames[0]); i++) {
        if (strcmp(bytes, nonCapturingVarNames[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void trieLookupAll(const Trie* trie,
                          uint64_t* results, size_t maxResults,
                          int* resultsIdx) {
    if (trie->hasValue) {
        if (*resultsIdx < maxResults) {
            results[(*resultsIdx)++] = trie->value;
        }
    }
    for (int j = 0; j < trie->branchesCount; j++) {
        trieLookupAll(trie->branches[j],
                      results, maxResults, resultsIdx);
    }
}

static void trieLookupImpl(bool isLiteral,
                           const Trie* trie,
                           const Zicl_Val* pattern, int patternLen, int patternIdx,
                           uint64_t* results, size_t maxResults,
                           int* resultsIdx) {
    
    int wordc = patternLen - patternIdx;
    if (wordc == 0) {
        if (trie->hasValue) {
            if (*resultsIdx < maxResults) {
                results[(*resultsIdx)++] = trie->value;
            }
            // TODO: Report if there are more than maxResults results?
            return;
        }
        return;
    }

    Zicl_Val term = pattern[patternIdx];
    enum { TERM_TYPE_LITERAL, TERM_TYPE_VARIABLE, TERM_TYPE_REST_VARIABLE } termType;
    char termVarName[100];
    if (!isLiteral && trieScanVariable(term, termVarName, 100)) {
        if (termVarName[0] == '.' && termVarName[1] == '.' && termVarName[2] == '.') {
            termType = TERM_TYPE_REST_VARIABLE;
        } else { termType = TERM_TYPE_VARIABLE; }
    } else { termType = TERM_TYPE_LITERAL; }

    for (int j = 0; j < trie->branchesCount; j++) {
        if (Zicl_QuickEquals(trie->branches[j]->key, term) || // Is there an exact pointer match?
            termType == TERM_TYPE_VARIABLE) { // Is the current lookup term a variable?

            trieLookupImpl(isLiteral, trie->branches[j],
                           pattern, patternLen, patternIdx + 1,
                           results, maxResults,
                           resultsIdx);

        } else if (termType == TERM_TYPE_REST_VARIABLE) {

            trieLookupAll(trie->branches[j],
                          results, maxResults,
                          resultsIdx);

        } else {
            char keyVarName[100];
            // Is the trie node (we're currently walking) a variable?
            if (!isLiteral && trieScanVariable(trie->branches[j]->key, keyVarName, 100)) {
                // Is the trie node a rest variable?
                if (keyVarName[0] == '.' && keyVarName[1] == '.' && keyVarName[2] == '.') {
                    trieLookupAll(trie->branches[j],
                                  results, maxResults,
                                  resultsIdx);

                } else { // Or is the trie node a normal variable?
                    trieLookupImpl(isLiteral, trie->branches[j],
                                   pattern, patternLen, patternIdx + 1,
                                   results, maxResults,
                                   resultsIdx);
                }
            } else {
                if (ziclEquals(trie->branches[j]->key, term)) {
                    trieLookupImpl(isLiteral, trie->branches[j],
                                   pattern, patternLen, patternIdx + 1,
                                   results, maxResults,
                                   resultsIdx);
                }
            }
        }
    }
}

// Recursively retire children.
static void trieRetireSubtree(const TrieAllocator* alloc, const Trie* trie) {
    for (int j = 0; j < trie->branchesCount; j++) {
        trieRetireSubtree(alloc, trie->branches[j]);
    }
    alloc->retireValue(trie->key);
    alloc->retire((Trie *)trie); /* Const cast */
}

static const Trie* trieRemoveImpl(bool isLiteral,
                                  const Trie* trie, const TrieAllocator* alloc,
                                  const Zicl_Val* pattern, int patternLen, int patternIdx,
                                  uint64_t* results, size_t maxResults,
                                  int* resultsIdx) {
    int wordc = patternLen - patternIdx;
    if (wordc == 0) {
        if (!trie->hasValue) return trie;
        if (*resultsIdx < maxResults) {
            results[(*resultsIdx)++] = trie->value;
        }
        if (trie->branchesCount == 0) {
            // This node has no children, so it's a leaf.
            // We'll go ahead and delete it.
            alloc->retireValue(trie->key);
            alloc->retire((Trie *)trie);
            return NULL;
        } else {
            // This isn't a leaf, but we still need to remove its
            // value. So we'll go ahead and COW it with a cleared value.
            Trie* kept = alloc->alloc(SIZEOF_TRIE(trie->branchesCount));
            memcpy(kept, trie, SIZEOF_TRIE(trie->branchesCount));
            kept->hasValue = false;
            kept->value = 0;
            // No need to free the branches or key, as ownership has moved to `kept`.
            alloc->retire((Trie *)trie); /* Const cast */
            return kept;
        }
    }

    Zicl_Val term = pattern[patternIdx];
    enum { TERM_TYPE_LITERAL, TERM_TYPE_VARIABLE, TERM_TYPE_REST_VARIABLE } termType;
    char termVarName[100];
    if (!isLiteral && trieScanVariable(term, termVarName, 100)) {
        if (termVarName[0] == '.' && termVarName[1] == '.' && termVarName[2] == '.') {
            termType = TERM_TYPE_REST_VARIABLE;
        } else { termType = TERM_TYPE_VARIABLE; }
    } else { termType = TERM_TYPE_LITERAL; }

    const Trie* newBranches[trie->branchesCount > 0 ? trie->branchesCount : 1];
    int newBranchesCount = 0;

    for (int j = 0; j < trie->branchesCount; j++) {
        const Trie* newBranch;
        // Easy cases:
        if (Zicl_QuickEquals(trie->branches[j]->key, term) || // Is there an exact pointer match?
            termType == TERM_TYPE_VARIABLE) { // Is the current lookup term a variable?

            newBranch = trieRemoveImpl(isLiteral,
                                       trie->branches[j],
                                       alloc,
                                       pattern, patternLen, patternIdx + 1,
                                       results, maxResults,
                                       resultsIdx);

        } else if (termType == TERM_TYPE_REST_VARIABLE) {
            trieLookupAll(trie->branches[j],
                          results, maxResults,
                          resultsIdx);
            trieRetireSubtree(alloc, trie->branches[j]);
            newBranch = NULL;

        } else {
            char keyVarName[100];
            // Is the trie node (we're currently walking) a variable?
            if (!isLiteral && trieScanVariable(trie->branches[j]->key, keyVarName, 100)) {
                // Is the trie node a rest variable?
                if (keyVarName[0] == '.' && keyVarName[1] == '.' && keyVarName[2] == '.') {
                    trieLookupAll(trie->branches[j],
                                  results, maxResults, resultsIdx);
                    trieRetireSubtree(alloc, trie->branches[j]);
                    newBranch = NULL;
                } else { // Or is the trie node a normal variable?
                    newBranch = trieRemoveImpl(isLiteral,
                                               trie->branches[j],
                                               alloc,
                                               pattern, patternLen, patternIdx + 1,
                                               results, maxResults,
                                               resultsIdx);
                }
            } else {
                if (ziclEquals(trie->branches[j]->key, term)) {
                    newBranch = trieRemoveImpl(isLiteral,
                                               trie->branches[j],
                                               alloc,
                                               pattern, patternLen, patternIdx + 1,
                                               results, maxResults,
                                               resultsIdx);
                } else {
                    newBranch = trie->branches[j];
                }
            }
        }

        if (newBranch != NULL) {
            newBranches[newBranchesCount++] = newBranch;
        }
    }
    if (newBranchesCount == 0) {
        // This node has no children, but it might still
        // have a value for itself.
        if (trie->hasValue) {
            Trie* kept = alloc->alloc(SIZEOF_TRIE(0));
            memcpy(kept, trie, SIZEOF_TRIE(0));
            kept->branchesCount = 0;
            alloc->retire((Trie *)trie); /* Const cast */
            return kept;
        } else {
            // No children and no value, so it's genuinely dead.
            alloc->retireValue(trie->key);
            alloc->retire((Trie *)trie); /* Const cast */
            return NULL;
        }
    }

    Trie* newTrie = alloc->alloc(SIZEOF_TRIE(newBranchesCount));
    memcpy(newTrie, trie, SIZEOF_TRIE(0));
    newTrie->branchesCount = newBranchesCount;
    memcpy(newTrie->branches, newBranches, newBranchesCount*sizeof(Trie*));
    alloc->retire((Trie *)trie); /* Const cast */
    return newTrie;
}

int trieLookup(const Trie* trie, const Zicl_List* pattern,
               uint64_t* results, size_t maxResults) {
    const Zicl_Val* patternItems = Zicl_ListItems(pattern);
    int patternLen = Zicl_ListLength(pattern);

    int resultCount = 0;
    trieLookupImpl(false, trie, patternItems, patternLen,
                   0, results, maxResults,
                   &resultCount);
    /* fprintf(stderr, "trieLookup: (%s) -> %d\n", clauseToString(pattern), resultCount); */
    return resultCount;
}

int trieLookupLiteral(const Trie* trie, const Zicl_List* pattern,
                      uint64_t* results, size_t maxResults) {
    const Zicl_Val* patternItems = Zicl_ListItems(pattern);
    int patternLen = Zicl_ListLength(pattern);

    int resultCount = 0;
    trieLookupImpl(true, trie, patternItems, patternLen,
                   0, results, maxResults,
                   &resultCount);
    return resultCount;
}

// Note: does _literal_ matching only, for now.
const Trie* trieRemove(const Trie* trie,
                       const TrieAllocator* alloc,
                       const Zicl_List* pattern,
                       uint64_t* results, size_t maxResults,
                       int* resultCount) {
    if (resultCount) *resultCount = 0;
    const Zicl_Val* patternItems = Zicl_ListItems(pattern);
    int patternLen = Zicl_ListLength(pattern);

    const Trie* newTrie = trieRemoveImpl(true, trie,
                                         alloc,
                                         patternItems, patternLen, 0,
                                         results, maxResults,
                                         resultCount);
    if (newTrie == NULL) {
        // The caller still expects the root node to exist, even if it's
        // empty, so we'll create an empty root to return to the caller.
        Trie* empty = alloc->alloc(SIZEOF_TRIE(0));
        *empty = (Trie) {
            .key = Zicl_EmptyVal,
            .hasValue = false,
            .value = 0,
            .branchesCount = 0
        };
        return empty;
    }
    return newTrie;
}
