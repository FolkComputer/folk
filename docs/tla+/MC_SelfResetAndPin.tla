---- MODULE MC_SelfResetAndPin ----
EXTENDS FolkAtomic, FiniteSets

(***************************************************************************)
(* Tests two subtle ownership corner cases under all interleavings:        *)
(*   1. Pinned owner: `tag` carries "tag_on" from v0 -> v1 (pinning        *)
(*      `M_owner`), then clears on v2. `pose` must NOT be tombstoned when  *)
(*      tag v0 is reaped, and MUST be tombstoned when tag v1 is reaped!    *)
(*   2. Self-reset: `When_SelfReset` matches "p0" (in `pose: 0`) and calls *)
(*      `Claim -init -key pose p_reset` (`pose: 1`). Because "pose" is in  *)
(*      `When_SelfReset`'s parentVmap, `seqOwner["pose"]` stays `M_owner`, *)
(*      so reaping `When_SelfReset` must NOT tombstone "p_reset" — and     *)
(*      `M_owner` dying at tag v2 MUST still clean up "p_reset"!           *)
(***************************************************************************)

MCAtomicallyKeys == {"tag", "pose"}
MCClauses == {"t0", "t1", "tag_on", "p0", "p_reset", "draw_reset"}

When_TagStep1  == [id |-> "tag_step1",  kind |-> "converged", targetKey |-> "tag",  initKey |-> "none"]
When_TagClear  == [id |-> "tag_clear",  kind |-> "converged", targetKey |-> "tag",  initKey |-> "none"]
When_StartPose == [id |-> "start_pose", kind |-> "when",      targetKey |-> "none", initKey |-> "pose", detached |-> FALSE]
When_SelfReset == [id |-> "self_reset", kind |-> "when",      targetKey |-> "none", initKey |-> "pose", detached |-> FALSE]
When_DrawReset == [id |-> "draw_reset", kind |-> "when",      targetKey |-> "none", initKey |-> "none"]

MCWhens == {When_TagStep1, When_TagClear, When_StartPose, When_SelfReset, When_DrawReset}

MCInitClaims == {
    [key |-> "tag", clause |-> "t0"],
    [key |-> "tag", clause |-> "tag_on"]
}
MCStaticClaims == {}

MCCandidateParents(when, stmtSet) ==
    CASE when = When_TagStep1  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "t0" } }
      [] when = When_TagClear  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "t1" } }
      [] when = When_StartPose -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "tag_on" } }
      [] when = When_SelfReset -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "p0" } }
      [] when = When_DrawReset -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "p_reset" } }
      [] OTHER                 -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_TagStep1  -> parentClauses = {"t0"}
      [] when = When_TagClear  -> parentClauses = {"t1"}
      [] when = When_StartPose -> parentClauses = {"tag_on"}
      [] when = When_SelfReset -> parentClauses = {"p0"}
      [] when = When_DrawReset -> parentClauses = {"p_reset"}
      [] OTHER                 -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_TagStep1  -> {[kind |-> "next",       clause |-> "t1"],
                                   [kind |-> "next",       clause |-> "tag_on"]}
      [] when = When_TagClear  -> {[kind |-> "clear_next", clause |-> "t1"]}
      [] when = When_StartPose -> {[kind |-> "init",       clause |-> "p0"]}
      [] when = When_SelfReset -> {[kind |-> "init",       clause |-> "p_reset"]}
      [] when = When_DrawReset -> {[kind |-> "claim",      clause |-> "draw_reset"]}
      [] OTHER                 -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["tag"] <= 2
    /\ latestConverged["pose"] <= 2

\* Safety: When_SelfReset NEVER steals ownership of `pose`.
SelfResetNeverOwns ==
    seqOwner["pose"] # <<When_SelfReset.id, {"p0"}>>

\* Liveness: eventually tag clears to v2 and everything is reaped cleanly!
EventuallyCleanedUp ==
    <> (/\ latestConverged["tag"] = 2
        /\ statements = {}
        /\ matches = {}
        /\ seqOwner["pose"] = NoOwner)

====
