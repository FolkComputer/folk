---- MODULE MC_ScopedCleanup ----
EXTENDS FolkAtomic, FiniteSets

(***************************************************************************)
(* Tests scoped Claim -init ownership + automatic tombstone cleanup:       *)
(*   - `tag` starts at v0 ("tag_on"), then clears via `Claim -next {}`.    *)
(*   - `When_StartPose` matches "tag_on" and spawns a scoped sequence      *)
(*     `pose` ("p0"), owned by `When_StartPose`'s Match.                   *)
(*   - `When_PoseNext` (`When -converged`) races to step `pose` from       *)
(*     "p0" -> "p1" while `tag` clears and reaps `When_StartPose`!         *)
(*   - `When_DrawPose` derives "draw0" / "draw1" from "p0" / "p1".         *)
(*                                                                         *)
(* TLC exhaustively checks all interleavings of `When_StartPose` dying     *)
(* before, during, or after `When_PoseNext` emits `Claim -next p1`!        *)
(***************************************************************************)

MCAtomicallyKeys == {"tag", "pose"}
MCClauses == {"tag_on", "p0", "p1", "draw0", "draw1"}

When_TagClear  == [id |-> "tag_clear",  kind |-> "converged", targetKey |-> "tag",  initKey |-> "none"]
When_StartPose == [id |-> "start_pose", kind |-> "when",      targetKey |-> "none", initKey |-> "pose", detached |-> FALSE]
When_PoseNext  == [id |-> "pose_next",  kind |-> "converged", targetKey |-> "pose", initKey |-> "none"]
When_DrawPose  == [id |-> "draw_pose",  kind |-> "when",      targetKey |-> "none", initKey |-> "none"]

MCWhens == {When_TagClear, When_StartPose, When_PoseNext, When_DrawPose}

MCInitClaims == {
    [key |-> "tag", clause |-> "tag_on"]
}
MCStaticClaims == {}

MCCandidateParents(when, stmtSet) ==
    CASE when = When_TagClear  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "tag_on" } }
      [] when = When_StartPose -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "tag_on" } }
      [] when = When_PoseNext  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "p0" } }
      [] when = When_DrawPose  -> { {s} : s \in { stmt \in stmtSet : stmt.clause \in {"p0", "p1"} } }
      [] OTHER                 -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_TagClear  -> parentClauses = {"tag_on"}
      [] when = When_StartPose -> parentClauses = {"tag_on"}
      [] when = When_PoseNext  -> parentClauses = {"p0"}
      [] when = When_DrawPose  -> Cardinality(parentClauses) = 1 /\ parentClauses \subseteq {"p0", "p1"}
      [] OTHER                 -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_TagClear  -> {[kind |-> "clear_next", clause |-> "tag_on"]}
      [] when = When_StartPose -> {[kind |-> "init",       clause |-> "p0"]}
      [] when = When_PoseNext  -> {[kind |-> "next",       clause |-> "p1"]}
      [] when = When_DrawPose  ->
            IF "p0" \in parentClauses THEN {[kind |-> "claim", clause |-> "draw0"]}
            ELSE {[kind |-> "claim", clause |-> "draw1"]}
      [] OTHER                 -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["tag"] <= 1
    /\ latestConverged["pose"] <= 2

\* Liveness: after tag clears, ALL statements and matches are eventually reaped
\* (no zombie `p0`/`p1`/`draw0`/`draw1` left behind, and no dangling owner).
EventuallyCleanedUp ==
    <> (/\ latestConverged["tag"] = 1
        /\ statements = {}
        /\ matches = {}
        /\ seqOwner["pose"] = NoOwner)

====
