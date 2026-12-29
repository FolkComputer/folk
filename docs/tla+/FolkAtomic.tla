---- MODULE FolkAtomic ----
EXTENDS Integers

(***************************************************************************)
(* DATA STRUCTURES                                                         *)
(*                                                                         *)
(* VersionMap:                                                             *)
(*   Function mapping a subset of AtomicallyKeys to Nat version numbers,   *)
(*   e.g. ("cam" :> 1 @@ "cfg" :> 0). Static/unversioned facts use {}.     *)
(*                                                                         *)
(* When (elements of constant set `Whens`):                                *)
(*   [                                                                     *)
(*     id        : STRING,     \* Name for debugging (e.g. "draw")         *)
(*     kind      : {"when", "converged", "nonatomic"},                     *)
(*                             \* "when"      = When ... { ... }           *)
(*                             \* "converged" = When -converged ... { ... }*)
(*                             \* "nonatomic" = When -nonatomically ...    *)
(*     targetKey : AtomicallyKeys \cup {NoKey},                            *)
(*                             \* Key stepped by `Claim -next` (or NoKey)  *)
(*     initKey   : AtomicallyKeys \cup {NoKey}                             *)
(*                             \* Key seeded by `Claim -init` (or NoKey)   *)
(*     \* Optional boolean field `detached` (default FALSE):               *)
(*     \*   FALSE = sequence owned by creating Match (auto-cleared on      *)
(*     \*           unmatch unless initKey is already in parentVmap)       *)
(*     \*   TRUE  = `-detached` (unowned, survives creating Match unmatch) *)
(*   ]                                                                     *)
(*                                                                         *)
(* ClaimAction (elements returned by `WhenBody(when, parentClauses)`):     *)
(*   [                                                                     *)
(*     kind   : {"claim", "next", "init", "clear_next", "clear_init"},     *)
(*                             \* Claim / -next / -init / -next {} /       *)
(*                             \* -init {}                                 *)
(*     clause : Clauses        \* Clause being claimed (ignored for clear) *)
(*   ]                                                                     *)
(*                                                                         *)
(* StatementEntry (elements of variable `statements`):                     *)
(*   Conceptually, each Statement in db.c is one `clause` holding a list   *)
(*   of active VersionMaps. Here we store the active pairs flatly as:      *)
(*   [                                                                     *)
(*     clause : Clauses,                                                   *)
(*     vmap   : VersionMap                                                 *)
(*   ]                                                                     *)
(*                                                                         *)
(* Match (elements of variable `matches`):                                 *)
(*   One live execution of a `When` on a specific set of `parentClauses`.  *)
(*   If the same `parentClauses` reappear under a new VersionMap, the      *)
(*   existing Match is pinned instead of re-running its body.              *)
(*   [                                                                     *)
(*     when          : Whens,              \* The When block               *)
(*     parentClauses : SUBSET Clauses,     \* Matched parent clauses       *)
(*     vmaps         : SUBSET VersionMap,  \* Active VersionMaps pinning it*)
(*     bodyVmap      : VersionMap,         \* VersionMap for body claims   *)
(*     bodyFinished  : BOOLEAN,            \* TRUE once body completed     *)
(*     pendingClaims : SUBSET ClaimAction, \* Body Claims not yet emitted  *)
(*     emittedClaims : SUBSET Clauses,     \* Present-step Claims emitted  *)
(*     pendingPins   : SUBSET VersionMap   \* Pins queued while ~finished  *)
(*   ]                                                                     *)
(***************************************************************************)

CONSTANTS
    AtomicallyKeys,     \* Set of Atomically keys (Zicl_Values)
    Clauses,            \* Set of Folk clauses
    Whens,              \* Set of When records (see DATA STRUCTURES above)
    InitClaims,         \* Set of [key |-> ..., clause |-> ...] from boot Claim -init
    StaticClaims,       \* Set of Clauses outside any Atomically scope
    NoKey,              \* Sentinel for targetKey / initKey when unused
    MaxLookahead,       \* >= 1 (1 = staged; 2 = 1-step pipelining)
    WhenMatches(_, _),  \* WhenMatches(when, parentClauses) \in BOOLEAN
    WhenBody(_, _)      \* WhenBody(when, parentClauses) \subseteq ClaimAction

ASSUME MaxLookahead \in Nat /\ MaxLookahead >= 1

VARIABLES
    statements,         \* Set of active StatementEntry records
    matches,            \* Set of live Match records
    latestConverged,    \* Function [AtomicallyKeys -> Int] (-1 = not yet converged)
    nextAlloc,          \* Function [AtomicallyKeys -> Nat] (next unallocated version)
    initVersions,       \* Set of <<key, version>> owned by Claim -init (or clear/tombstone)
    nextVersions,       \* Set of <<key, version>> owned by Claim -next (or clear_next)
    seqOwner            \* Function [AtomicallyKeys -> MatchId \cup {NoOwner}]

vars == <<statements, matches, latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

-----------------------------------------------------------------------------
\* VersionMap & Ownership Helpers
-----------------------------------------------------------------------------

EmptyVersionMap == [entryKey \in {} |-> 0]

SingletonVersionMap(key, version) == [entryKey \in {key} |-> version]

NoOwner == <<NoKey, {}>>

MatchId(match) == <<match.when.id, match.parentClauses>>

IsDetached(when) == "detached" \in DOMAIN when /\ when.detached

Compatible(vmap1, vmap2) ==
    \A key \in (DOMAIN vmap1 \cap DOMAIN vmap2) : vmap1[key] = vmap2[key]

Merge(vmap1, vmap2) ==
    [key \in (DOMAIN vmap1 \cup DOMAIN vmap2) |->
        IF key \in DOMAIN vmap1 THEN vmap1[key] ELSE vmap2[key]]

AllCompatible(parents) ==
    \A stmt1, stmt2 \in parents : Compatible(stmt1.vmap, stmt2.vmap)

MergeAll(parents) ==
    LET allKeys == UNION { DOMAIN stmt.vmap : stmt \in parents } IN
    [key \in allKeys |-> (CHOOSE stmt \in parents : key \in DOMAIN stmt.vmap).vmap[key]]

ParentClauses(parents) ==
    { stmt.clause : stmt \in parents }

\* A VersionMap is externally visible iff every key in it is at latestConverged.
IsCurrent(vmap, converged) ==
    \A key \in DOMAIN vmap : vmap[key] = converged[key]

\* Superseded versions (< latestConverged) are awaiting GC and never start new work.
NotSuperseded(vmap, converged) ==
    \A key \in DOMAIN vmap : vmap[key] >= converged[key]

\* Lookahead gate: reactive work only runs within MaxLookahead of latestConverged.
WithinLookahead(vmap, converged) ==
    \A key \in DOMAIN vmap : vmap[key] <= converged[key] + MaxLookahead

UnconvergedPairs(vmap, converged) ==
    LET unconvergedKeys == { key \in DOMAIN vmap : vmap[key] > converged[key] } IN
    { <<key, vmap[key]>> : key \in unconvergedKeys }

EffectiveClaimVmap(when, vmap) ==
    IF when.kind = "nonatomic" THEN EmptyVersionMap ELSE vmap

HasClaims == initVersions \cup nextVersions

\* Every <<key, version>> whose inflightCount is currently held by `match`.
MatchInflightPairs(match, converged) ==
    LET bodyTracked ==
            IF match.bodyFinished THEN {}
            ELSE IF match.when.kind = "nonatomic" THEN {}
            ELSE IF match.when.kind = "converged" THEN
                IF match.when.targetKey \in DOMAIN match.bodyVmap
                THEN { <<match.when.targetKey, match.bodyVmap[match.when.targetKey] + 1>> }
                ELSE {}
            ELSE UnconvergedPairs(match.bodyVmap, converged)
        pinTracked ==
            UNION { UnconvergedPairs(pinVmap, converged) : pinVmap \in match.pendingPins }
    IN bodyTracked \cup pinTracked

HasInflight(key, version) ==
    \E match \in matches : <<key, version>> \in MatchInflightPairs(match, latestConverged)

-----------------------------------------------------------------------------
\* Match Construction & Discovery
-----------------------------------------------------------------------------

MakeMatch(when, parentClauses, parentVmap, initVersion) ==
    LET bodyVmap == IF when.kind = "nonatomic" THEN EmptyVersionMap
                    ELSE IF when.initKey # NoKey
                         THEN Merge(SingletonVersionMap(when.initKey, initVersion), parentVmap)
                         ELSE parentVmap
    IN [when          |-> when,
        parentClauses |-> parentClauses,
        vmaps         |-> { parentVmap },
        bodyVmap      |-> bodyVmap,
        bodyFinished  |-> FALSE,
        pendingClaims |-> WhenBody(when, parentClauses),
        emittedClaims |-> {},
        pendingPins   |-> {}]

\* Override in MC config to prune non-matching subsets for TLC.
CandidateParents(when, stmtSet) == SUBSET stmtSet \ {{}}

\* Eligible parent set for a normal When / When -nonatomically.
ValidImmediateParents(when, parents, stmtSet, converged) ==
    /\ when \in Whens /\ when.kind \in {"when", "nonatomic"}
    /\ parents \in SUBSET stmtSet /\ parents # {}
    /\ WhenMatches(when, ParentClauses(parents))
    /\ AllCompatible(parents)
    /\ LET mergedVmap == MergeAll(parents) IN
       /\ NotSuperseded(mergedVmap, converged)
       /\ WithinLookahead(mergedVmap, converged)

\* No live Match exists yet for (when, parentClauses) -> spawn a new Match and run its body.
EnabledNewImmediateMatch(when, parents, stmtSet, liveMatches, converged) ==
    /\ ValidImmediateParents(when, parents, stmtSet, converged)
    /\ ~\E match \in liveMatches :
           match.when = when /\ match.parentClauses = ParentClauses(parents)

\* A live Match already exists for (when, parentClauses), and mergedVmap isn't pinned/queued yet.
EnabledPinMatch(match, parents, stmtSet, converged) ==
    /\ ValidImmediateParents(match.when, parents, stmtSet, converged)
    /\ match.parentClauses = ParentClauses(parents)
    /\ LET mergedVmap == MergeAll(parents) IN
       /\ mergedVmap \notin match.vmaps
       /\ mergedVmap \notin match.pendingPins

\* When -converged whose merged VersionMap is now current and not already matched.
EnabledNewConvergedMatch(when, parents, stmtSet, liveMatches, converged) ==
    /\ when \in Whens /\ when.kind = "converged"
    /\ parents \in SUBSET stmtSet /\ parents # {}
    /\ WhenMatches(when, ParentClauses(parents))
    /\ AllCompatible(parents)
    /\ IsCurrent(MergeAll(parents), converged)
    /\ ~\E match \in liveMatches :
           match.when = when /\ match.parentClauses = ParentClauses(parents)

-----------------------------------------------------------------------------
\* Initial State & Actions
-----------------------------------------------------------------------------

Init ==
    LET initKeys  == { item.key : item \in InitClaims }
        initConv  == [key \in AtomicallyKeys |-> -1]
        initAlloc == [key \in AtomicallyKeys |-> IF key \in initKeys THEN 1 ELSE 0]
        initStmts == { [clause |-> item.clause, vmap |-> SingletonVersionMap(item.key, 0)] : item \in InitClaims }
                     \cup { [clause |-> clause, vmap |-> EmptyVersionMap] : clause \in StaticClaims }
    IN
    /\ latestConverged = initConv
    /\ nextAlloc       = initAlloc
    /\ statements      = initStmts
    /\ matches         = {}
    /\ initVersions    = { <<key, 0>> : key \in initKeys }
    /\ nextVersions    = {}
    /\ seqOwner        = [key \in AtomicallyKeys |-> NoOwner]

\* Helper: has an -init or owner-death tombstone already been allocated on
\* `key` strictly after `ver`?
HasNewerInit(key, ver) ==
    \E v \in (ver + 1)..(nextAlloc[key] - 1) : <<key, v>> \in initVersions

\* Spawn a new Match when no live Match exists for (when, parentClauses).
\* If when.initKey # NoKey:
\*   - `-detached` always allocates a fresh version and clears ownership to NoOwner.
\*   - Scoped (default) when initKey \notin DOMAIN parentVmap: allocates a fresh
\*     version and claims ownership of initKey for newMatch.
\*   - Scoped self-reset (initKey \in DOMAIN parentVmap): if a newer -init or
\*     owner-death tombstone already exists (> parentVmap[initKey]), the stale
\*     self-reset is dropped; otherwise allocates a fresh version while preserving
\*     the outer seqOwner[initKey].
SpawnNewMatch(when, parents) ==
    /\ EnabledNewImmediateMatch(when, parents, statements, matches, latestConverged)
    /\ LET parentVmap    == MergeAll(parents)
           isSelfReset   == when.initKey # NoKey /\ when.initKey \in DOMAIN parentVmap /\ ~IsDetached(when)
           dropSelfInit  == isSelfReset /\ HasNewerInit(when.initKey, parentVmap[when.initKey])
           allocatesInit == when.initKey # NoKey /\ ~dropSelfInit
           initVersion   == IF allocatesInit THEN nextAlloc[when.initKey] ELSE 0
           bodyWhen      == IF dropSelfInit THEN [when EXCEPT !.initKey = NoKey] ELSE when
           rawMatch      == MakeMatch(bodyWhen, ParentClauses(parents), parentVmap, initVersion)
           newMatch      == [rawMatch EXCEPT !.when = when,
                                             !.pendingClaims = IF dropSelfInit
                                                               THEN { a \in rawMatch.pendingClaims : a.kind \notin {"init", "clear_init"} }
                                                               ELSE rawMatch.pendingClaims]
       IN
       /\ matches'      = matches \cup { newMatch }
       /\ nextAlloc'    = IF allocatesInit
                          THEN [nextAlloc EXCEPT ![when.initKey] = @ + 1]
                          ELSE nextAlloc
       /\ initVersions' = IF allocatesInit
                          THEN initVersions \cup { <<when.initKey, initVersion>> }
                          ELSE initVersions
       /\ seqOwner'     = IF allocatesInit THEN
                              IF IsDetached(when)
                              THEN [seqOwner EXCEPT ![when.initKey] = NoOwner]
                              ELSE IF when.initKey \notin DOMAIN parentVmap
                                   THEN [seqOwner EXCEPT ![when.initKey] = MatchId(newMatch)]
                                   ELSE seqOwner
                          ELSE seqOwner
       /\ UNCHANGED <<statements, latestConverged, nextVersions>>

\* Unchanged parentClauses reappeared under a new VersionMap:
\*   - If bodyFinished: pin immediately and propagate VersionMap to emittedClaims (no re-run).
\*   - If ~bodyFinished: queue in pendingPins (holds inflightCount until body finishes).
PinOrQueueMatch(match, parents) ==
    /\ match \in matches
    /\ EnabledPinMatch(match, parents, statements, latestConverged)
    /\ LET pinVmap   == MergeAll(parents)
           claimVmap == EffectiveClaimVmap(match.when, pinVmap)
       IN
       IF match.bodyFinished THEN
           /\ matches'    = (matches \ {match})
                            \cup { [match EXCEPT !.vmaps = @ \cup { pinVmap }] }
           /\ statements' = statements
                            \cup { [clause |-> c, vmap |-> claimVmap] : c \in match.emittedClaims }
           /\ UNCHANGED <<latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>
       ELSE
           /\ matches'    = (matches \ {match})
                            \cup { [match EXCEPT !.pendingPins = @ \cup { pinVmap }] }
           /\ UNCHANGED <<statements, latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Emit a present-step `Claim` from a running Match body (forbidden in When -converged).
EmitClaim(match, action) ==
    /\ match \in matches
    /\ ~match.bodyFinished
    /\ match.when.kind # "converged"
    /\ action \in match.pendingClaims /\ action.kind = "claim"
    /\ statements' = statements \cup { [clause |-> action.clause, vmap |-> match.bodyVmap] }
    /\ matches'    = (matches \ {match})
                     \cup { [match EXCEPT !.pendingClaims = @ \ {action},
                                          !.emittedClaims = @ \cup {action.clause}] }
    /\ UNCHANGED <<latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Emit a `Claim -init` into the INIT version allocated when this Match spawned.
EmitInit(match, action) ==
    /\ match \in matches
    /\ ~match.bodyFinished
    /\ match.when.initKey # NoKey
    /\ action \in match.pendingClaims /\ action.kind = "init"
    /\ LET initKey == match.when.initKey
           initVer == match.bodyVmap[initKey]
       IN
       /\ statements' = statements \cup { [clause |-> action.clause,
                                           vmap   |-> SingletonVersionMap(initKey, initVer)] }
       /\ matches'    = (matches \ {match})
                        \cup { [match EXCEPT !.pendingClaims = @ \ {action}] }
       /\ UNCHANGED <<latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Emit an explicit empty clear `Claim -init {}`: version was allocated at spawn
\* with 0 statements, so simply consume the action.
EmitClearInit(match, action) ==
    /\ match \in matches
    /\ ~match.bodyFinished
    /\ match.when.initKey # NoKey
    /\ action \in match.pendingClaims /\ action.kind = "clear_init"
    /\ matches' = (matches \ {match})
                  \cup { [match EXCEPT !.pendingClaims = @ \ {action}] }
    /\ UNCHANGED <<statements, latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Emit a `Claim -next` (or explicit empty clear `Claim -next {}`): advances ONLY targetKey.
\* Drops stale -next if nextVersion was already claimed by Claim -init (or tombstone)
\* or already converged.
EmitNext(match, action) ==
    /\ match \in matches
    /\ ~match.bodyFinished
    /\ action \in match.pendingClaims /\ action.kind \in {"next", "clear_next"}
    /\ match.when.targetKey \in DOMAIN match.bodyVmap
    /\ LET targetKey   == match.when.targetKey
           nextVersion == match.bodyVmap[targetKey] + 1
           isDropped   == \/ <<targetKey, nextVersion>> \in initVersions
                          \/ nextVersion <= latestConverged[targetKey]
       IN
       /\ statements'   = IF isDropped \/ action.kind = "clear_next" THEN statements
                          ELSE statements \cup { [clause |-> action.clause,
                                                  vmap   |-> SingletonVersionMap(targetKey, nextVersion)] }
       /\ nextVersions' = IF isDropped THEN nextVersions
                          ELSE nextVersions \cup { <<targetKey, nextVersion>> }
       /\ nextAlloc'    = IF isDropped THEN nextAlloc
                          ELSE [nextAlloc EXCEPT ![targetKey] = IF @ <= nextVersion THEN nextVersion + 1 ELSE @]
       /\ matches'      = (matches \ {match})
                          \cup { [match EXCEPT !.pendingClaims = @ \ {action}] }
       /\ UNCHANGED <<latestConverged, initVersions, seqOwner>>

\* Worker finishes evaluating a Match body; pendingPins can now drain.
FinishMatchBody(match) ==
    /\ match \in matches
    /\ ~match.bodyFinished
    /\ match.pendingClaims = {}
    /\ matches' = (matches \ {match}) \cup { [match EXCEPT !.bodyFinished = TRUE] }
    /\ UNCHANGED <<statements, latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Drain one queued pin after bodyFinished: attach pinVmap and propagate to emittedClaims.
DrainPendingPin(match, pinVmap) ==
    /\ match \in matches
    /\ match.bodyFinished
    /\ pinVmap \in match.pendingPins
    /\ LET claimVmap == EffectiveClaimVmap(match.when, pinVmap) IN
       /\ matches'    = (matches \ {match})
                        \cup { [match EXCEPT !.pendingPins = @ \ {pinVmap},
                                             !.vmaps       = @ \cup {pinVmap}] }
       /\ statements' = statements
                        \cup { [clause |-> c, vmap |-> claimVmap] : c \in match.emittedClaims }
       /\ UNCHANGED <<latestConverged, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Key converges to nextVersion once all atomic When work (new matches, pins, in-flight bodies/pins)
\* for (key, nextVersion) has completed.
Converge(key) ==
    LET nextVersion == latestConverged[key] + 1 IN
    /\ <<key, nextVersion>> \in HasClaims
    /\ ~HasInflight(key, nextVersion)
    \* No unspawned atomic When match depending on (key, nextVersion).
    /\ ~\E when \in { w \in Whens : w.kind = "when" } :
           \E parents \in CandidateParents(when, statements) :
               /\ EnabledNewImmediateMatch(when, parents, statements, matches, latestConverged)
               /\ key \in DOMAIN MergeAll(parents)
               /\ MergeAll(parents)[key] = nextVersion
    \* No unpinned atomic When match depending on (key, nextVersion).
    /\ ~\E match \in { m \in matches : m.when.kind = "when" } :
           \E parents \in CandidateParents(match.when, statements) :
               /\ EnabledPinMatch(match, parents, statements, latestConverged)
               /\ key \in DOMAIN MergeAll(parents)
               /\ MergeAll(parents)[key] = nextVersion
    /\ LET convNext == [latestConverged EXCEPT ![key] = nextVersion]
           newConvergedMatches ==
               UNION {
                   { MakeMatch(when, ParentClauses(parents), MergeAll(parents), 0) :
                       parents \in { p \in CandidateParents(when, statements) :
                                       EnabledNewConvergedMatch(when, p, statements, matches, convNext) } } :
                   when \in { w \in Whens : w.kind = "converged" }
               }
       IN
       /\ latestConverged' = convNext
       /\ matches'         = matches \cup newConvergedMatches
       /\ UNCHANGED <<statements, nextAlloc, initVersions, nextVersions, seqOwner>>

\* Background GC: reap all statements and Match pins for a superseded (key, oldVersion).
\* If any Match dies (no remaining vmaps or pendingPins), automatically emit an empty
\* tombstone -init version for every sequence key currently owned by that Match!
ReapVersion(key, oldVersion) ==
    /\ oldVersion < latestConverged[key]
    /\ LET IsDeadVmap(vmap) == key \in DOMAIN vmap /\ vmap[key] = oldVersion
           deadStmts == { s \in statements : IsDeadVmap(s.vmap) }
           reapableMatches ==
               { m \in matches : m.bodyFinished /\ \E v \in m.vmaps : IsDeadVmap(v) }
           survivingMatches ==
               { m \in reapableMatches :
                     { v \in m.vmaps : ~IsDeadVmap(v) } # {} \/ m.pendingPins # {} }
           dyingMatches == reapableMatches \ survivingMatches
           tombstoneKeys ==
               { k \in AtomicallyKeys : \E m \in dyingMatches : seqOwner[k] = MatchId(m) }
       IN
       /\ (deadStmts # {} \/ reapableMatches # {})
       /\ statements'   = statements \ deadStmts
       /\ matches'      = (matches \ reapableMatches)
                          \cup { [m EXCEPT !.vmaps = { v \in m.vmaps : ~IsDeadVmap(v) }] :
                                   m \in survivingMatches }
       /\ seqOwner'     = [k \in AtomicallyKeys |->
                              IF k \in tombstoneKeys THEN NoOwner ELSE seqOwner[k]]
       /\ initVersions' = initVersions \cup { <<k, nextAlloc[k]>> : k \in tombstoneKeys }
       /\ nextAlloc'    = [k \in AtomicallyKeys |->
                              IF k \in tombstoneKeys THEN nextAlloc[k] + 1 ELSE nextAlloc[k]]
       /\ UNCHANGED <<latestConverged, nextVersions>>

Next ==
    \/ \E when \in { w \in Whens : w.kind \in {"when", "nonatomic"} } :
           \E parents \in CandidateParents(when, statements) : SpawnNewMatch(when, parents)
    \/ \E match \in matches :
           \E parents \in CandidateParents(match.when, statements) : PinOrQueueMatch(match, parents)
    \/ \E match \in matches : \E action \in match.pendingClaims :
           EmitClaim(match, action) \/ EmitInit(match, action)
           \/ EmitClearInit(match, action) \/ EmitNext(match, action)
    \/ \E match \in matches : FinishMatchBody(match)
    \/ \E match \in matches : \E pinVmap \in match.pendingPins : DrainPendingPin(match, pinVmap)
    \/ \E key \in AtomicallyKeys : Converge(key)
    \/ \E key \in AtomicallyKeys :
           \E oldVer \in 0..(latestConverged[key] - 1) : ReapVersion(key, oldVer)

Fairness ==
    /\ WF_vars(\E when \in { w \in Whens : w.kind \in {"when", "nonatomic"} } :
                  \E parents \in CandidateParents(when, statements) : SpawnNewMatch(when, parents))
    /\ WF_vars(\E match \in matches :
                  \E parents \in CandidateParents(match.when, statements) : PinOrQueueMatch(match, parents))
    /\ WF_vars(\E match \in matches : \E action \in match.pendingClaims :
                  EmitClaim(match, action) \/ EmitInit(match, action)
                  \/ EmitClearInit(match, action) \/ EmitNext(match, action))
    /\ WF_vars(\E match \in matches : FinishMatchBody(match))
    /\ WF_vars(\E match \in matches : \E pinVmap \in match.pendingPins : DrainPendingPin(match, pinVmap))
    /\ \A key \in AtomicallyKeys : WF_vars(Converge(key))
    /\ \A key \in AtomicallyKeys :
           WF_vars(\E oldVer \in 0..(latestConverged[key] - 1) : ReapVersion(key, oldVer))

Spec == Init /\ [][Next]_vars /\ Fairness

-----------------------------------------------------------------------------
\* Observable State & Properties
-----------------------------------------------------------------------------

VisibleStatements ==
    { stmt \in statements : IsCurrent(stmt.vmap, latestConverged) }

VisibleAtomicStatements ==
    { stmt \in statements : DOMAIN stmt.vmap # {} /\ IsCurrent(stmt.vmap, latestConverged) }

NoTornState ==
    \A stmt1, stmt2 \in VisibleStatements : Compatible(stmt1.vmap, stmt2.vmap)

NoSpeculativeLeaks ==
    \A stmt \in VisibleStatements : \A key \in DOMAIN stmt.vmap : ~HasInflight(key, stmt.vmap[key])

\* -init (including clears/tombstones) and -next never share the same version number.
NoMixedVersionOwner ==
    initVersions \cap nextVersions = {}

\* No gaps in version numbers below nextAlloc[key].
ContiguousVersions ==
    \A key \in AtomicallyKeys :
        \A ver \in 0..(nextAlloc[key] - 1) :
            <<key, ver>> \in HasClaims

\* At most one live Match per (when, parentClauses) — guarantees no duplicate body runs.
UniqueLiveMatches ==
    \A m1, m2 \in matches :
        (m1.when = m2.when /\ m1.parentClauses = m2.parentClauses) => m1 = m2

\* Every non-detached sequence owner must be a live Match.
OwnerIsLiveOrNone ==
    \A key \in AtomicallyKeys :
        seqOwner[key] # NoOwner => \E m \in matches : MatchId(m) = seqOwner[key]

\* Newly allocated versions must always be strictly ahead of latestConverged.
NoWriteToConvergedVersion ==
    \A pair \in (HasClaims' \ HasClaims) :
        pair[2] > latestConverged[pair[1]]

ValidVersionWrites ==
    [][NoWriteToConvergedVersion]_vars

SingleKeyStep ==
    \/ VisibleAtomicStatements' = VisibleAtomicStatements
    \/ \E key \in AtomicallyKeys :
        /\ latestConverged'[key] = latestConverged[key] + 1
        /\ \A otherKey \in AtomicallyKeys \ {key} : latestConverged'[otherKey] = latestConverged[otherKey]

Refinement == [][SingleKeyStep]_vars

====
