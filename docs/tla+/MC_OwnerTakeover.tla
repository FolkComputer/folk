---- MODULE MC_OwnerTakeover ----
EXTENDS FolkAtomic, FiniteSets

(***************************************************************************)
(* Tests two ownership handoff cases under all interleavings:              *)
(*   1. Scoped takeover: `src1` spawns `M1` owning `cam` ("f1"), then      *)
(*      `src1` clears while `src2` spawns `M2` taking over `cam` ("f2").   *)
(*      Whether `M1` dies before or after `M2` spawns, "draw2" must        *)
(*      eventually be visible (M1 dying must not wipe out M2's takeover).  *)
(*   2. `-detached`: `src1` also spawns `M_det` with `detached = TRUE`     *)
(*      emitting "saved_val" on `saved`. When `src1` clears and `M_det`    *)
(*      dies, "saved_val" must survive!                                    *)
(***************************************************************************)

MCAtomicallyKeys == {"src1", "src2", "cam", "saved"}
MCClauses == {"s1_on", "s2_on", "f1", "f2", "draw1", "draw2", "saved_val"}

When_ClearSrc1 == [id |-> "clear_s1", kind |-> "converged", targetKey |-> "src1", initKey |-> "none"]
When_Owner1    == [id |-> "owner1",   kind |-> "when",      targetKey |-> "none", initKey |-> "cam",   detached |-> FALSE]
When_Owner2    == [id |-> "owner2",   kind |-> "when",      targetKey |-> "none", initKey |-> "cam",   detached |-> FALSE]
When_Detached  == [id |-> "detached", kind |-> "when",      targetKey |-> "none", initKey |-> "saved", detached |-> TRUE]
When_DrawCam   == [id |-> "draw_cam", kind |-> "when",      targetKey |-> "none", initKey |-> "none"]

MCWhens == {When_ClearSrc1, When_Owner1, When_Owner2, When_Detached, When_DrawCam}

MCInitClaims == {
    [key |-> "src1", clause |-> "s1_on"],
    [key |-> "src2", clause |-> "s2_on"]
}
MCStaticClaims == {}

MCCandidateParents(when, stmtSet) ==
    CASE when = When_ClearSrc1 -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "s1_on" } }
      [] when = When_Owner1    -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "s1_on" } }
      [] when = When_Owner2    -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "s2_on" } }
      [] when = When_Detached  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "s1_on" } }
      [] when = When_DrawCam   -> { {s} : s \in { stmt \in stmtSet : stmt.clause \in {"f1", "f2"} } }
      [] OTHER                 -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_ClearSrc1 -> parentClauses = {"s1_on"}
      [] when = When_Owner1    -> parentClauses = {"s1_on"}
      [] when = When_Owner2    -> parentClauses = {"s2_on"}
      [] when = When_Detached  -> parentClauses = {"s1_on"}
      [] when = When_DrawCam   -> Cardinality(parentClauses) = 1 /\ parentClauses \subseteq {"f1", "f2"}
      [] OTHER                 -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_ClearSrc1 -> {[kind |-> "clear_next", clause |-> "s1_on"]}
      [] when = When_Owner1    -> {[kind |-> "init",       clause |-> "f1"]}
      [] when = When_Owner2    -> {[kind |-> "init",       clause |-> "f2"]}
      [] when = When_Detached  -> {[kind |-> "init",       clause |-> "saved_val"]}
      [] when = When_DrawCam   ->
            IF "f1" \in parentClauses THEN {[kind |-> "claim", clause |-> "draw1"]}
            ELSE {[kind |-> "claim", clause |-> "draw2"]}
      [] OTHER                 -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["src1"] <= 1
    /\ latestConverged["src2"] <= 0
    /\ latestConverged["saved"] <= 0
    /\ latestConverged["cam"] <= 2

\* Note: if M2 spawned BEFORE M1 spawned, M1 would take over from M2 and then
\* M1 dying would tombstone cam (which is valid when M1 is the last writer).
\* We verify that:
\*   1. `saved_val` (detached) ALWAYS survives `src1` clearing!
\*   2. Whenever `M2` is the final owner of `cam`, "draw2" is eventually visible!
EventuallyConsistent ==
    /\ <> (latestConverged["src1"] = 1
           /\ \E s \in VisibleStatements : s.clause = "saved_val")
    /\ [] (seqOwner["cam"] = <<When_Owner2.id, {"s2_on"}>> =>
           <> (seqOwner["cam"] # <<When_Owner2.id, {"s2_on"}>> \/
               \E s \in VisibleStatements : s.clause = "draw2"))

====
