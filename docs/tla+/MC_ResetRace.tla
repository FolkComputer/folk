---- MODULE MC_ResetRace ----
EXTENDS FolkAtomic, FiniteSets

MCAtomicallyKeys == {"cam", "cfg"}
MCClauses == {"f0", "f1", "f_reset", "c0", "c1", "draw0", "draw1", "draw_reset"}

When_CamNext  == [id |-> "cam_next",  kind |-> "converged", targetKey |-> "cam",  initKey |-> "none"]
When_Draw     == [id |-> "draw",      kind |-> "when",      targetKey |-> "none", initKey |-> "none"]
When_CfgNext  == [id |-> "cfg_next",  kind |-> "when",      targetKey |-> "cfg",  initKey |-> "none"]
When_ResetCam == [id |-> "reset_cam", kind |-> "when",      targetKey |-> "none", initKey |-> "cam"]

MCWhens == {When_CamNext, When_Draw, When_CfgNext, When_ResetCam}

MCInitClaims == {
    [key |-> "cam", clause |-> "f0"],
    [key |-> "cfg", clause |-> "c0"]
}
MCStaticClaims == {}

MCCandidateParents(when, stmtSet) ==
    CASE when = When_CamNext  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "f0" } }
      [] when = When_Draw     -> { {s} : s \in { stmt \in stmtSet : stmt.clause \in {"f0", "f1", "f_reset"} } }
      [] when = When_CfgNext  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "c0" } }
      [] when = When_ResetCam -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "c1" } }
      [] OTHER                -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_CamNext  -> parentClauses = {"f0"}
      [] when = When_Draw     -> Cardinality(parentClauses) = 1 /\ parentClauses \subseteq {"f0", "f1", "f_reset"}
      [] when = When_CfgNext  -> parentClauses = {"c0"}
      [] when = When_ResetCam -> parentClauses = {"c1"}
      [] OTHER                -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_CamNext  -> {[kind |-> "next",  clause |-> "f1"]}
      [] when = When_Draw     ->
            IF "f0" \in parentClauses      THEN {[kind |-> "claim", clause |-> "draw0"]}
            ELSE IF "f1" \in parentClauses THEN {[kind |-> "claim", clause |-> "draw1"]}
            ELSE {[kind |-> "claim", clause |-> "draw_reset"]}
      [] when = When_CfgNext  -> {[kind |-> "next",  clause |-> "c1"]}
      [] when = When_ResetCam -> {[kind |-> "init",  clause |-> "f_reset"]}
      [] OTHER                -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["cam"] <= 2
    /\ latestConverged["cfg"] <= 1

NoResetCollision ==
    \A s1, s2 \in statements :
        (/\ s1.clause = "f_reset"
         /\ s2.clause \in {"f0", "f1"}
         /\ "cam" \in DOMAIN s1.vmap
         /\ "cam" \in DOMAIN s2.vmap)
            => s1.vmap["cam"] # s2.vmap["cam"]

EventuallyReachesFinal ==
    /\ <> (latestConverged["cfg"] = 1)
    /\ <> (\E stmt \in VisibleStatements : stmt.clause = "draw_reset")

====
