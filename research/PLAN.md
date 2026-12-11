# Fix plan: small commits from the findings

This plan turns [`FINDINGS.md`](FINDINGS.md) into small, separately checkable
commits that fix leaks, errors and performance problems. Each commit gets its
own before-and-after check from the reproducers, the sanitizers, CBMC, TLC or
Tracy.

Written 2026-12-11. The findings were measured on `587e242`. `main` was at
`0e35826` when this was written.

## What changed on `main` since the findings

`main` is 22 commits ahead of `587e242`. The relevant changes are:

- **#285 and #286:** the worker code moved into `worker.c`, and match
  cancellation was rewritten (`workerCancelPending`,
  `WorkerCancellationState`).
- **Blocked workers now park:** a worker that sysmon sees as blocked waits on
  `sem_wait(&self->reactivate)`, and `workerReactivateOrSpawn` reuses parked
  workers before it spawns new ones.

Status of each finding on `0e35826`, from reading the code. Nothing was re-run.

| Finding | On `main` | Where |
|---|---|---|
| E1 prefix of a `/...rest/` pattern fires the rule | still present | `clauseUnify`, `folk.c:111`; the HACK at `editor/editor.folk:62` |
| E2 `On unmatch` outside a match | still present | `DestructorFunc`, `folk.c:401` (`self->currentMatch` is not checked) |
| E3 `KILL` diagnostic reads a freed clause | probably gone | the diagnostic is no longer in `matchRemoveSelf`; `traceItem` is now in `worker.c`. Re-run `repro/kill-diagnostic.folk` under ASan to confirm |
| E9 off-by-one in `trieScanVariable` | still present | `trie.c:232` (`varLen > sizeOutVarName`) |
| E10 `exit(1)` on a large query or retract | still present | `db.c:1095`, `1128`, `1498`, `1642`, `1704` |
| E12 body runs twice | still present | FIXME at `folk.c:1245` |
| E13 `shgetp_null` under a read lock | still present | `block-stats.c:36`, `:50`, `:54`; `output-redirection.c:200`, `:218`, `:225`; check `db.c:1664` too |
| E14 stale `$lineno == 4` test; no test timeout | still present | `test/backtrace.folk:19`; `Makefile:62` |
| E16 zero-length VLA | still present | `folk.c:834` |
| O1 idle spin | partly fixed | blocked workers park, but idle workers still spin: `workerSteal` calls `sched_yield`, `worker.c:246`. Re-measure before changing anything |
| O2 environment re-parse and `rename` per firing | still present | `folk.c:912-940`; `prelude.tcl:158-160` |
| Leaks | never measured | `trie.c:387` and `:398` say "FIXME: this leaks"; LeakSanitizer never reports because `Exit!` uses `_exit` |

Not re-checked: E4 to E8, E11, E15, and the TSan half of E16 (`workQueue`
publication, now in `worker.c`).

## Plan

Base each fix on `main`, one branch or PR per group. Every commit states its
check in the message.

### 0. Re-baseline (no fixes)

1. Rebase or merge `research/` onto `main`. Fix any paths that broke when the
   code moved into `worker.c`. Re-run `research/repro/run.sh`,
   `research/verify/run-tests.sh` under ASan+UBSan and TSan, and
   `research/bench/run-all.sh`. Update the status table above.
2. `Makefile`: give `make test` a per-test timeout (for example
   `timeout 60 ./folk $$test`). In `test/backtrace.folk` and `test/fn.folk`,
   compare `[lindex [split $lineno :] 0]`.
3. Leak visibility: in sanitizer builds, give `Exit!` a path that calls `exit`,
   not `_exit`, or call `__lsan_do_leak_check()` before `_exit`, so
   LeakSanitizer reports. Also build a Tracy variant with memory zones
   (`TracyCAlloc`/`TracyCFree` around the clause and statement allocators) and
   lock zones on `currentItemMutex` and the db locks.

### 1. Crashes and memory errors

4. **E2:** return a Tcl error from `DestructorFunc` when
   `self->currentMatch == NULL`, as
   `CurrentMatchInheritStatementDestructors!` does. Check:
   `repro/unmatch-at-top-level.folk` and `test/python.folk`.
5. **E9:** change `>` to `>=` in `trieScanVariable`. Check:
   `make -C research/verify cbmc` reports 0 failures, down from 1 of 837.
6. **E10, retract:** `dbRetractStatements` grows its buffer, or returns an
   error, instead of calling `exit(1)`. Check:
   `repro/retract-too-many.folk`.
7. **E10, query:** the same for `dbQuery`. Check:
   `repro/too-many-results.folk`.
8. **E16:** in `runBlock`, size the array as `nBindings*2 + 1`, or branch on
   zero bindings. Check: the UBSan count drops by 17.
9. **E3:** only if step 1 still reproduces it. Format under
   `currentItemMutex`, and free the clause only after `currentItem` is
   cleared.

### 2. Wrong matches

10. **E1:** in `clauseUnify`, fail when the lengths differ and no rest
    variable takes up the extra terms. Check: `test/options.folk` and
    `repro/prefix-fires-rest-rule.folk`.
11. Remove the HACK guard in `editor/editor.folk:61-63`.

### 3. Races

12. **E13, block stats:** in `block-stats.c`, use a lookup that keeps a local
    index (`stbds_hmget_key_ts`), or take the write lock. Check: the TSan
    reports from this file disappear, and `make -C research/verify stbds-race`
    passes.
13. **E13, output redirection:** the same in `output-redirection.c`.
14. **E12:** first add the dedupe to `model/Folk.tla` and check that
    `MC_Race` passes. Then reject a second attach of the same (rule,
    statement) pair in `dbInsertMatch`. Check: `repro/double-run.folk` runs
    no body twice.

### 4. Leaks

15. Fix the two `trie.c` FIXME leaks, one commit each. Then fix whatever
    LeakSanitizer and Tracy's memory view report after step 3, one site per
    commit, each with the LSan report before and after.

### 5. Performance (Tracy capture before and after each)

16. **O2:** guard the `rename` in `applyBlock` with `exists -command`.
    Measured: 57 µs became 13 µs with 40 fns. Check:
    `research/bench/run-costs.sh`.
17. **O2:** test for `__atomicallyKey` without parsing the environment twice
    (`folk.c:934-940`), for example by keeping the marker as its own term.
    Check: `JimParseSubBrace` falls in the 40-fn flame graph.
18. **O1:** only if the re-baseline still shows idle CPU burn. Park idle
    workers on the existing semaphore or a futex and wake one on push. Check:
    `bench/idle.folk` CPU and thread count, and the pipeline p99.9.

Deferred:

- **E4 to E8 and E11:** these are decisions about the language's semantics,
  not small fixes.
- **O3 and O4:** these wait until O1 has landed, because the size of the
  worker pool skews every other measurement.

## Further verification ideas (from the earlier session)

1. Annotate the locks in `db.c` and `worker.c` and build with clang
   `-Wthread-safety`. This was tried on a toy copy only: it catches the E13
   and E16 shapes, but not a pointer copied out and used after unlock.
2. Write a reference matcher in Tcl and compare it exhaustively against the
   trie over a tiny alphabet, in both arrival orders (E1, E6 to E8).
3. Run GenMC on `epoch.c`, and on two removers in `matchRemoveSelf`.
4. Run CBMC on every fixed-size buffer: `traceItem`, and the E10 buffers.
