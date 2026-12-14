#ifndef EPOCH_H
#define EPOCH_H

#include <stdbool.h>

#include "libzicl.h"

// Call this at startup from each thread that will use epoch-based
// reclamation.
void epochThreadInit();
void epochThreadDestroy();

void epochBegin();

// You can call this whenever, as long as it's always from the same
// thread.
void epochGlobalCollect();

// You should only do the below while in an epoch:

// Reversible operations:
// Allocate from the heap.
void *epochAlloc(size_t sz);
// Reference a value.
Zicl_Val epochRefValue(Zicl_Val val);
// 'Pseudo-free' a pointer (mark it for potential retirement at the
// end of the epoch).
void epochFree(void *ptr);
// 'Pseudo-deref' a value (mark it for potential derefing at the
// end of the epoch).
void epochFreeValue(Zicl_Val val);

// Undo all allocations and frees on this thread since it called
// epochBegin. You're still in the epoch when this returns.
void epochReset();

// Also commits all allocations and frees (pointer retirements) from
// the current epoch.
void epochEnd();

#endif
