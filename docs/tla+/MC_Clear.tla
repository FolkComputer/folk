---- MODULE MC_Clear ----
EXTENDS FolkAtomic, FiniteSets

(***************************************************************************)
(* Tests explicit `Claim -next {}` (clear_next) and `Claim -init {}`       *)
(* (clear_init) racing with each other and with a normal derived When.     *)
(***************************************************************************)

MCAtomicallyKeys == {"k1", "k2"}
MCClauses == {"a0", "a_derived", "b0", "b_derived"}

When_ClearNext == [id |-> "clear_next", kind |-> "converged", targetKey |-> "k1", initKey |-> "none"]
When_Derived1  == [id |-> "derived1",   kind |-> "when",      targetKey |-> "none", initKey |-> "none"]
When_ClearInit == [id |-> "clear_init", kind |-> "when",      targetKey |-> "none", initKey |-> "k2", detached |-> TRUE]
When_Derived2  == [id |-> "derived2",   kind |-> "when",      targetKey |-> "none", initKey |-> "none"]

MCWhens == {When_ClearNext, When_Derived1, When_ClearInit, When_Derived2}

MCInitClaims == {
    [key |-> "k1", clause |-> "a0"],
    [key |-> "k2", clause |-> "b0"]
}
MCStaticClaims == {}

MCCandidateParents(when, stmtSet) ==
    CASE when = When_ClearNext -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "a0" } }
      [] when = When_Derived1  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "a0" } }
      [] when = When_ClearInit -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "b0" } }
      [] when = When_Derived2  -> { {s} : s \in { stmt \in stmtSet : stmt.clause = "b0" } }
      [] OTHER                 -> {}

MCWhenMatches(when, parentClauses) ==
    CASE when = When_ClearNext -> parentClauses = {"a0"}
      [] when = When_Derived1  -> parentClauses = {"a0"}
      [] when = When_ClearInit -> parentClauses = {"b0"}
      [] when = When_Derived2  -> parentClauses = {"b0"}
      [] OTHER                 -> FALSE

MCWhenBody(when, parentClauses) ==
    CASE when = When_ClearNext -> {[kind |-> "clear_next", clause |-> "a0"]}
      [] when = When_Derived1  -> {[kind |-> "claim",      clause |-> "a_derived"]}
      [] when = When_ClearInit -> {[kind |-> "clear_init", clause |-> "b0"]}
      [] when = When_Derived2  -> {[kind |-> "claim",      clause |-> "b_derived"]}
      [] OTHER                 -> {}

NoEmptyVersionFlip ==
    /\ \A key \in AtomicallyKeys : latestConverged[key] >= 0 => <<key, latestConverged[key]>> \in HasClaims
    /\ latestConverged["k1"] <= 1
    /\ latestConverged["k2"] <= 1

EventuallyBothCleared ==
    <> (/\ latestConverged["k1"] = 1
        /\ latestConverged["k2"] = 1
        /\ statements = {}
        /\ matches = {})

====
