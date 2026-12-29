---- MODULE MC_FolkAtomic ----
EXTENDS FolkAtomic, FiniteSets

MCAtomicallyKeys == {"cam", "cfg"}

MCClauses == {
    "f0", "f1", "f2", "f_reset",
    "c0", "c1", "cfg_tag", "cfg_derived",
    "draw0", "draw1", "draw2", "draw_reset",
    "join", "log"
}

When_CamNext    == [id |-> "cam_next",    kind |-> "converged", targetKey |-> "cam",  initKey |-> "none"]
When_CamNoop    == [id |-> "cam_noop",    kind |-> "converged", targetKey |-> "cam",  initKey |-> "none"]
When_Draw       == [id |-> "draw",        kind |-> "when",      targetKey |-> "none", initKey |-> "none"]
When_CfgNext    == [id |-> "cfg_next",    kind |-> "when",      targetKey |-> "cfg",  initKey |-> "none"]
When_CfgDerived == [id |-> "cfg_derived", kind |-> "when",      targetKey |-> "none", initKey |-> "none"]
When_ResetCam   == [id |-> "reset_cam",   kind |-> "when",      targetKey |-> "none", initKey |-> "cam"]
When_Join       == [id |-> "join",        kind |-> "when",      targetKey |-> "none", initKey |-> "none"]
When_Log        == [id |-> "log",         kind |-> "nonatomic", targetKey |-> "none", initKey |-> "none"]

MCWhens == {
    When_CamNext, When_CamNoop, When_Draw,
    When_CfgNext, When_CfgDerived, When_ResetCam,
    When_Join, When_Log
}

MCInitClaims == {
    [key |-> "cam", clause |-> "f0"],
    [key |-> "cfg", clause |-> "c0"],
    [key |-> "cfg", clause |-> "cfg_tag"]
}

MCStaticClaims == {}

\* Prune candidate parent sets by When clause/arity (semantically identical to SUBSET stmtSet \ {{}}).
MCCandidateParents(when, stmtSet) ==
    CASE when = When_CamNext    -> { {s} : s \in { stmt \in stmtSet : stmt.clause \in {"f0", "f1"} } }
      [] when = When_CamNoop    -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "f2" } }
      [] when = When_Draw       -> { {s} : s \in { stmt \in stmtSet : stmt.clause \in {"f0", "f1", "f2", "f_reset"} } }
      [] when = When_CfgNext    -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "c0" } }
      [] when = When_CfgDerived -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "cfg_tag" } }
      [] when = When_ResetCam   -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "c1" } }
      [] when = When_Join       -> { {s1, s2} : s1 \in { stmt \in stmtSet : stmt.clause \in {"f0", "f1", "f2", "f_reset"} },
                                                s2 \in { stmt \in stmtSet : stmt.clause \in {"c0", "c1"} } }
      [] when = When_Log        -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "draw0" } }
      [] OTHER                  -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_CamNext    -> Cardinality(parentClauses) = 1 /\ parentClauses \subseteq {"f0", "f1"}
      [] when = When_CamNoop    -> parentClauses = {"f2"}
      [] when = When_Draw       -> Cardinality(parentClauses) = 1 /\ parentClauses \subseteq {"f0", "f1", "f2", "f_reset"}
      [] when = When_CfgNext    -> parentClauses = {"c0"}
      [] when = When_CfgDerived -> parentClauses = {"cfg_tag"}
      [] when = When_ResetCam   -> parentClauses = {"c1"}
      [] when = When_Join       -> Cardinality(parentClauses) = 2
                                   /\ (parentClauses \cap {"f0", "f1", "f2", "f_reset"}) # {}
                                   /\ (parentClauses \cap {"c0", "c1"}) # {}
      [] when = When_Log        -> parentClauses = {"draw0"}
      [] OTHER                  -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_CamNext    ->
            IF "f0" \in parentClauses THEN {[kind |-> "next", clause |-> "f1"]}
            ELSE {[kind |-> "next", clause |-> "f2"]}
      [] when = When_CamNoop    -> {}
      [] when = When_Draw       ->
            IF "f0" \in parentClauses      THEN {[kind |-> "claim", clause |-> "draw0"]}
            ELSE IF "f1" \in parentClauses THEN {[kind |-> "claim", clause |-> "draw1"]}
            ELSE IF "f2" \in parentClauses THEN {[kind |-> "claim", clause |-> "draw2"]}
            ELSE {[kind |-> "claim", clause |-> "draw_reset"]}
      [] when = When_CfgNext    ->
            \* Passes unchanged "cfg_tag" forward alongside new "c1" to exercise Match pinning & pendingPins.
            {[kind |-> "next", clause |-> "c1"],
             [kind |-> "next", clause |-> "cfg_tag"]}
      [] when = When_CfgDerived -> {[kind |-> "claim", clause |-> "cfg_derived"]}
      [] when = When_ResetCam   -> {[kind |-> "init",  clause |-> "f_reset"]}
      [] when = When_Join       -> {[kind |-> "claim", clause |-> "join"]}
      [] when = When_Log        -> {[kind |-> "claim", clause |-> "log"]}
      [] OTHER                  -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["cam"] <= 3
    /\ latestConverged["cfg"] <= 1

NoResetCollision ==
    \A s1, s2 \in statements :
        (/\ s1.clause = "f_reset"
         /\ s2.clause \in {"f0", "f1", "f2"}
         /\ "cam" \in DOMAIN s1.vmap
         /\ "cam" \in DOMAIN s2.vmap)
            => s1.vmap["cam"] # s2.vmap["cam"]

\* Liveness: cfg reaches 1 with pinned "cfg_derived" visible, and cam's reset converges and is drawn.
EventuallyReachesFinal ==
    /\ <> (latestConverged["cfg"] = 1
           /\ \E stmt \in VisibleStatements : stmt.clause = "cfg_derived")
    /\ <> (\E stmt \in VisibleStatements : stmt.clause = "draw_reset")

====
