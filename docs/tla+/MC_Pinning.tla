---- MODULE MC_Pinning ----
EXTENDS FolkAtomic, FiniteSets

MCAtomicallyKeys == {"cfg"}
MCClauses == {"c0", "c1", "cfg_tag", "cfg_derived"}

When_CfgNext    == [id |-> "cfg_next",    kind |-> "when", targetKey |-> "cfg",  initKey |-> "none"]
When_CfgDerived == [id |-> "cfg_derived", kind |-> "when", targetKey |-> "none", initKey |-> "none"]

MCWhens == {When_CfgNext, When_CfgDerived}

MCInitClaims == {
    [key |-> "cfg", clause |-> "c0"],
    [key |-> "cfg", clause |-> "cfg_tag"]
}
MCStaticClaims == {}

MCCandidateParents(when, stmtSet) ==
    CASE when = When_CfgNext    -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "c0" } }
      [] when = When_CfgDerived -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "cfg_tag" } }
      [] OTHER                  -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_CfgNext    -> parentClauses = {"c0"}
      [] when = When_CfgDerived -> parentClauses = {"cfg_tag"}
      [] OTHER                  -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_CfgNext    -> {[kind |-> "next",  clause |-> "c1"],
                                    [kind |-> "next",  clause |-> "cfg_tag"]}
      [] when = When_CfgDerived -> {[kind |-> "claim", clause |-> "cfg_derived"]}
      [] OTHER                  -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["cfg"] <= 1

EventuallyReachesFinal ==
    <> (latestConverged["cfg"] = 1
        /\ \E stmt \in VisibleStatements : stmt.clause = "cfg_derived")

====
