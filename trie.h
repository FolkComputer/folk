#ifndef TRIE_H
#define TRIE_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

#include <libzicl.h>

typedef struct Trie Trie;
struct Trie {
    // Trie owns a reference to `key`.
    Zicl_Val key;

    // In practice, we store a statement ref in this slot.
    bool hasValue;
    uint64_t value;

    int32_t branchesCount;
    const Trie* branches[];
};
#define SIZEOF_TRIE(CAPACITY_BRANCHES) (sizeof(Trie) + (CAPACITY_BRANCHES)*sizeof(Trie*))

const Trie* trieNew();

typedef struct TrieAllocator {
    void *(*alloc)(size_t);
    void  (*retire)(void*);
    Zicl_Val (*refValue)(Zicl_Val);
    void  (*retireValue)(Zicl_Val);
} TrieAllocator;

// The `alloc` parameter is called by the trie functions to
// heap-allocate memory. This is so that you (the caller) can supply a
// custom allocator that can track & later reverse allocations if you
// encounter a conflict that requires a retry (i.e., in a CAS loop).
// 
// The `retire` parameter is called to free any nodes that are being
// replaced when you call `trieAdd` or `trieRemove`. You can pass
// normal `free` if you have no concurrent access; otherwise, you'll
// want to wrap the trie access in some memory reclamation scheme and
// have your `retire` implementation defer reclamation until it's
// guaranteed that no one else is accessing the old trie.

// `refValue` takes a reference to a term that will be stored as a branch's
// key, and returns the value the trie should keep. If the allocator supports
// retries, it must make this reversible so a failed CAS can undo it
// (epochRefValue does that).
//
// `retireValue` releases a key reference when a branch is discarded or
// removed. Like `retire`, it may defer the actual Zicl_DropRef until it is
// safe for concurrent readers (epochFreeValue does that).

// Returns a new Trie that is like `trie` with `clause` added. Retains a
// reference to each term in `clause`, so the caller doesn't need to keep
// the values alive after this call.
const Trie* trieAdd(const Trie* trie,
                    const TrieAllocator* alloc,
                    const Zicl_List* clause, uint64_t value);

// Returns a new Trie that is `trie` with all clauses matching
// `pattern` removed. Fills `results` with the values of all removed
// clauses. Never returns NULL.
const Trie* trieRemove(const Trie* trie,
                       const TrieAllocator* alloc,
                       const Zicl_List* pattern,
                       uint64_t* results, size_t maxResults,
                       int* resultCount);

// Fills `results` with the values of all clauses matching `pattern`.
int trieLookup(const Trie* trie, const Zicl_List* pattern,
               uint64_t* results, size_t maxResults);

// Only looks for literal matches of `literal` in the trie (does not
// treat /variable/ as a variable). Used to check for an
// already-existing statement whenever a statement is inserted.
int trieLookupLiteral(const Trie* trie, const Zicl_List* literal,
                      uint64_t* results, size_t maxResults);

bool trieScanVariable(Zicl_Val term, char* outVarName, int sizeOutVarName);
bool trieVariableNameIsNonCapturing(Zicl_Val varName);

#endif
