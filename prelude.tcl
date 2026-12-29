# This file gets re-evaluated on every new Tcl interpreter that spins
# up, so multiple times, possibly in parallel, possibly even late in
# the lifetime of the Folk system.
#
# It's sort of the only place you can create genuine globals that you
# can guarantee will be available on any Folk process/block.

lappend ::auto_path "./vendor"
source "lib/c.tcl"
source "lib/math.tcl"
source "lib/text.tcl"

set pid [pid]

proc unknown {cmdName args} {
    if {[regexp {<C:([^ ]+)>} $cmdName -> cid]} {
        # Allow C libraries to be callable from any thread, because we
        # load the library into the Tcl interpreter for a given thread
        # on demand.

        # Is it a C file? load it now.
        if {[llength [info commands $cmdName]] == 0} {
            # HACK: somehow this keeps getting called repeatedly which
            # causes a leak??
            load /tmp/$cid.so
        }
        proc <C:$cid> {procName args} {cid} { tailcall "<C:$cid> $procName" {*}$args }
        if {[llength $args] == 0} {
            return
        }
        tailcall $cmdName {*}$args

    } elseif {[regexp {<library:([^ ]+)>} $cmdName -> tclfile]} {
        # Allow Tcl `library create` libraries to be callable from any
        # thread, because we load the library into the Tcl interpreter
        # for a given thread on demand.
        source $tclfile
        tailcall $cmdName {*}$args

    } else {
        set fnVarName ^$cmdName
        upvar $fnVarName fn
        if {[info exists fn]} {
            if {[llength $fn] == 1} {
                # fn[0] is a sealed obj that includes its own
                # environment (probably passed through a statement)
                # and can just be applied to args.
                set fnObj [lindex $fn 0]
                uplevel 1 [list local proc $cmdName \
                             args [list [list fnObj $fnObj]] \
                             { tailcall {*}$fnObj {*}$args }]
                tailcall $cmdName {*}$args
            }

            lassign $fn argNames body sourceInfo
            if {[info source $body] ne $sourceInfo} {
                set body [info source $body {*}$sourceInfo]
            }

            upvar __envStack envStack
            # Walk the env stack backwards (innermost env first) until
            # we find the fn.
            for {set i $([llength $envStack] - 1)} {$i >= 0} {incr i -1} {
                set env [lindex $envStack $i]
                if {[dict exists $env $fnVarName]} {
                    break
                }
            }
            if {$i < 0} {
                error "unknown: Did not find fn $cmdName in env stack"
            }

            # We found the function somewhere in the env stack.

            # Merge all envs up to and including envStack[i] to create
            # the lexical environment for fn.
            set env [dict merge {*}[lrange $envStack 0 $i]]
            dict set env __envStack $envStack
            dict set env __env $env

            set envPairs [list]
            dict for {k v} $env { lappend envPairs [list $k $v] }
            uplevel 1 [list local proc $cmdName \
                           $argNames $envPairs $body]

            tailcall $cmdName {*}$args
        }
    }

    tailcall error "Unknown command '$cmdName'"
}

proc captureEnvStack {} {
    # Capture and return the lexical environment at the caller.

    upvar __env oldEnv
    if {![info exists oldEnv]} { set oldEnv {} }

    # Get all changed variables and serialize them, to fake lexical
    # scope.
    set env [dict create]
    set upNames [uplevel 1 {list {*}[info statics] {*}[info locals]}]
    foreach name $upNames {
        if {[string match "__*" $name]} { continue }

        upvar $name value
        if {![dict exists $oldEnv $name] ||
            $value ne [dict get $oldEnv $name]} {

            dict set env $name $value
        }
    }

    return [list {*}[uplevel 1 set __envStack] $env]
}

$::realStdout buffering line
$::realStderr buffering none
stdout buffering line

rename exec __exec
proc ::exec {args} {
    # For background exec (ending with &), redirect stdout and stderr
    # to the current thread-local output files so the subprocess's
    # output lands in the right per-program /tmp/ file.
    if {[lindex $args end] eq "&"} {
        if {[info exists ::_folk_localStdout] && [info exists ::_folk_localStderr]} {
            set hasStdout [lsearch -regexp $args {^>@}]
            set hasStderr [lsearch -regexp $args {^2>@}]
            set insertions {}
            if {$hasStdout == -1} { lappend insertions >@ $::_folk_localStdout }
            if {$hasStderr == -1} { lappend insertions 2>@ $::_folk_localStderr }
            set args [lreplace $args end end {*}$insertions &]
        }
    } else {
        # For non-background exec, replace >@stdout / 2>@stderr with
        # the thread-local output channels so subprocess output lands
        # in the right per-program /tmp/ file.
        if {[info exists ::_folk_localStdout]} {
            set i [lsearch -exact $args {>@stdout}]
            if {$i != -1} { set args [lreplace $args $i $i >@ $::_folk_localStdout] }
        }
        if {[info exists ::_folk_localStderr]} {
            set i [lsearch -exact $args {2>@stderr}]
            if {$i != -1} { set args [lreplace $args $i $i 2>@ $::_folk_localStderr] }
        }
    }
    tailcall __exec {*}$args
}

proc applyBlock {body envStack} {pid} {
    set env [dict merge {*}$envStack]
    foreach name [dict keys $env] {
        if {[string index $name 0] eq "^"} {
            # Delete any old version of the fn that may exist in
            # command-space. We want to reload this one when it
            # gets called.
            try {
                rename [string range $name 1 end] {}
            } on error e {}
        }
    }

    dict set env __envStack $envStack
    dict set env __env $env

    set newThis [dict getdef $env this <unknown>]
    if {![info exists ::this] || $newThis ne $::this} {
        # Flush before switching so any buffered data from the previous
        # program drains to the correct fd before we switch.
        if {[info exists ::this]} { stdout flush }
        set ::this $newThis
        # Install thread-local stdout/stderr so all subsequent write()/puts/
        # fprintf/printf calls go to the local files for this $this.
        __installLocalStdoutAndStderr $::this
    }

    set names [dict keys $env]
    set values [dict values $env]
    tailcall apply [list $names $body] {*}$values
}

proc evaluateBlock {whenBody envStack} {
    try {
        applyBlock $whenBody $envStack
    } on error {err opts} {
        set errorInfo [dict get $opts -errorinfo]
        set this $([info exists ::this] ? $::this : [lindex $errorInfo 1])
        puts stderr "\nError while running $this: $err\n  [errorInfo $err $errorInfo]"
        if {[__isInSubscription]} {
            Say -init -on $this -key $this-error $this has error $err with info $opts
        } else {
            Say -nonatomically $this has error $err with info $opts
        }
    }
}

# Each attempt runs as a child When, with a snapshot of the caller's
# environment. Only errors in the body itself are retried, not child errors.
proc Supervise {body} {
    set match [__currentMatchRef]
    if {$match eq "" || [__isInSubscription]} {
        error "Supervise requires a match outside a subscription"
    }
    set source [info source $body]
    set environment [uplevel captureEnvStack]
    set wrapper {
        set __superviseBody [info source $__superviseBody {*}$__superviseSource]
        set __superviseCode [catch $__superviseBody __superviseResult __superviseOptions]
        Say -nonatomically Supervised [__currentWhenRef] returned \
            [list $__superviseCode $__superviseResult $__superviseOptions]
    }
    # Include the enclosing match so concurrent supervisors get distinct rules.
    set env [list {*}$environment [dict create __superviseMatch $match \
        __superviseBody $body __superviseSource $source]]
    while true {
        set rule [SayWithSource {*}$source 0 nonatomic {} {} when $wrapper with environment $env]
        if {$rule eq ""} { return }
        try -signal {
            while {![llength [set finished [QuerySimple! false Supervised $rule returned /outcome/]]]} {
                if {![__statementIsAlive $rule]} { return }
                sleep 0.01
            }
            lassign [dict get [lindex $finished 0] outcome] code result options
        } finally {
            set retracted [Retract! $rule]
        }
        if {!$retracted} { return }

        switch $code {
            0 - 4 { # Normal completion and continue start another attempt.
            }
            1 {
                puts stderr "Supervise: $result; retrying in one second"
                sleep 1
            }
            2 { return {*}$options $result }
            3 { return }
            default { return -code $code $result }
        }
    }
}

proc fn {args} {
    if {[llength $args] == 1} {
        set fnName [lindex $args 0]

        if {[uplevel info exists $fnName]} {
            upvar $fnName fnObj

            # They want to just be able to call an existing fn that
            # already exists in scope as a `fnName` variable.

            # Create this function (both in lexical variable scope, so
            # it can be inherited by child scopes, and in
            # callable-function namespace) and then return.

            uplevel 1 [list set ^$fnName [list $fnObj]]
            proc $fnName args {fnObj} { tailcall {*}$fnObj {*}$args }
            return
        }

        # They just want to capture an existing fn + env as a
        # self-contained value, to share in a statement or
        # whatever. This is a pretty slow operation.

        upvar ^$fnName fn

        # TODO: Probably not safe to call outside the original context
        # where the fn was defined.

        set envStack [uplevel captureEnvStack]

        # Call like [{*}[fn hello] 1 2] should be equivalent to [hello
        # 1 2].
        return [list apply {{fn envStack args} {
            lassign $fn argNames body sourceInfo
            if {[info source $body] ne $sourceInfo} {
                set body [info source $body {*}$sourceInfo]
            }

            set env [dict merge {*}$envStack]
            dict set env __envStack $envStack
            dict set env __env $env
            
            set argNames [list {*}[dict keys $env] {*}$argNames]
            tailcall apply [list $argNames $body] \
                {*}[dict values $env] \
                {*}$args
        }} $fn $envStack]
    }
    lassign $args fnName argNames body

    # Creates a variable in the caller lexical env called ^$name. Our
    # custom unknown implementation will check ^$name on call.
    #
    # Note that we _don't_ capture an environment into
    # ^$name. Instead, we assume that the enclosing environment will
    # be captured later anyway (that's how you would get this
    # function! we don't expect people to pass it around really), so
    # the caller of this function will just rehydrate that enclosing
    # environment.
    uplevel 1 [list set ^$fnName [list $argNames $body [info source $body]]]

    # In case they actually want to call the fn in the same context,
    # we make a proc immediately also:

    # We need to use tailcall here to preserve the filename/lineno
    # info for $body for some reason.
    # TODO: also capture info statics?
    tailcall proc $fnName $argNames [uplevel info locals] $body
}

proc assert condition {
    if {![uplevel 1 [list expr $condition]]} {
        return -code error "assertion failed: $condition"
    }
}
namespace eval ::library {
    # statics is a list of names to capture from the surrounding
    # context.
    proc create {args} {
        if {[llength $args] == 1} {
            set name library
            set body [lindex $args 0]
            set statics {}
        } elseif {[llength $args] == 2} {
            lassign $args name body
            set statics {}
        } elseif {[llength $args] == 3} {
            lassign $args name statics body
        } else {
            error "library create: Invalid arguments"
        }
        set tclfile [file tempfile /tmp/${name}_XXXXXX].tcl

        set statics [lmap static $statics {list $static [uplevel set $static]}]
        set tclcode [list apply {{tclfile statics body bodySourceInfo} {
            foreach static $statics {
                lassign $static name value
                namespace eval ::<library:$tclfile> [list variable $name $value]
            }
            namespace eval ::<library:$tclfile> [info source $body {*}$bodySourceInfo]
            namespace eval ::<library:$tclfile> {namespace ensemble create}
        }} $tclfile $statics $body [info source $body]]

        set tclfd [open $tclfile w]; puts $tclfd $tclcode; close $tclfd
        return "<library:$tclfile>"
    }
    namespace ensemble create
}

proc baretime body { string map {" microseconds per iteration" ""} [uplevel 1 [list time $body]] }

proc Say {args} {
    set callerInfo [info frame -1]
    set sourceFileName [dict get $callerInfo file]
    set sourceLineNumber [dict get $callerInfo line]

    set keepMs 0
    set atomicMode "inherit"
    set atomicKey ""
    set hasKey false
    set hasOn false
    set on ""
    set saveHold false
    set isDetached false
    set destructorCode {}

    set pattern [list]
    set isWith false
    for {set i 0} {$i < [llength $args]} {incr i} {
        set term [lindex $args $i]
        if {$term eq "--"} {
            incr i
            lappend pattern {*}[lrange $args $i end]
            break
        } elseif {$term eq {-keep}} { # e.g., -keep 3ms
            incr i
            set keep [lindex $args $i]
            if {[string match {*ms} $keep]} {
                set keepMs [string range $keep 0 end-2]
            } else {
                error "Say: invalid keep value [string range $keep 0 end]"
            }
        } elseif {$term eq "-nonatomically"} {
            if {$atomicMode ne "inherit"} {
                error "Say: cannot combine -nonatomically with -$atomicMode"
            }
            set atomicMode "nonatomic"
        } elseif {$term eq "-init"} {
            if {$atomicMode ne "inherit"} {
                error "Say: cannot combine -init with -$atomicMode"
            }
            set atomicMode "init"
        } elseif {$term eq "-next"} {
            if {$atomicMode ne "inherit"} {
                error "Say: cannot combine -next with -$atomicMode"
            }
            set atomicMode "next"
        } elseif {$term eq "-key"} {
            incr i
            set atomicKey [lindex $args $i]
            set hasKey true
        } elseif {$term eq "-on"} {
            incr i
            set on [lindex $args $i]
            set hasOn true
        } elseif {$term eq "-save"} {
            set saveHold true
        } elseif {$term eq "-detached"} {
            set isDetached true
        } elseif {$term eq "-destructor"} {
            incr i
            set destructorCode [lindex $args $i]
        } else {
            lappend pattern $term
        }

        if {$term eq "with"} {
            # HACK: now we should keep an eye out for "handler"; we
            # want to attach the lexical scope to "with handler
            # {...}".
            set isWith true
        } elseif {$isWith && $term eq "handler"} {
            set handler [lindex $args $i+1]
            set envStack [uplevel captureEnvStack]
            lset args $i+1 [list applyBlock $handler $envStack]
        }
    }
    if {($hasKey || $hasOn || $saveHold) && $atomicMode ne "init" && $atomicMode ne "next"} {
        error "Say: -key/-on/-save can only be used with -init or -next"
    }
    if {$isDetached && $atomicMode ne "init"} {
        error "Say: -detached can only be used with -init"
    }
    if {$atomicMode eq "init" && ($isDetached || $saveHold)} {
        set atomicMode "init-detached"
    }

    # Explicit empty clear: `Say -init/-next -key $k {}`, `Claim -init/-next -key $k {}`,
    # or `Wish -init/-next -key $k {}`.
    if {([llength $pattern] == 1 && [lindex $pattern 0] eq "") ||
        ([llength $pattern] == 3 &&
         ([lindex $pattern 1] eq "claims" || [lindex $pattern 1] eq "wishes") &&
         [lindex $pattern 2] eq "")} {
        set pattern [list]
    }

    set rawKey $atomicKey
    if {$hasOn || $saveHold} {
        if {!$hasOn} {
            set on [uplevel 1 {expr {[info exists this] ? $this : "<unknown>"}}]
        }
        set atomicKey [list $on {*}$rawKey]
    }

    if {$saveHold} {
        Notify: save hold on $on with key $rawKey clause $pattern
    }

    tailcall SayWithSource $sourceFileName $sourceLineNumber \
        $keepMs \
        $atomicMode \
        $atomicKey \
        $destructorCode \
        {*}$pattern
}
proc Claim {args} { upvar this this; tailcall Say [expr {[info exists this] ? $this : "<unknown>"}] claims {*}$args }
proc Wish {args} { upvar this this; tailcall Say [expr {[info exists this] ? $this : "<unknown>"}] wishes {*}$args }
# returns the statement to Say/Assert (minus the envStack), as well as all bound variable names
proc desugarWhen {pattern body {whenOptions {}}} {
    set varNamesWillBeBound [list]
    set isNegated false
    for {set i 0} {$i < [llength $pattern]} {incr i} {
        set term [lindex $pattern $i]
        if {$term eq "&"} {
            # Desugar this join into nested Whens.
            set remainingPattern [lrange $pattern $i+1 end]
            set pattern [lrange $pattern 0 $i-1]
            for {set j 0} {$j < [llength $remainingPattern]} {incr j} {
                set remainingTerm [lindex $remainingPattern $j]
                if {[regexp {^/([^/ ]+)/$} $remainingTerm -> remainingVarName] &&
                    $remainingVarName in $varNamesWillBeBound} {
                    lset remainingPattern $j \$$remainingVarName
                }
            }
            set body [list When {*}$whenOptions {*}$remainingPattern $body]
            set whenOptions {}
            break

        } elseif {[set varName [__scanVariable $term]] != 0} {
            if {[__variableNameIsNonCapturing $varName]} {
            } elseif {$varName eq "nobody" || $varName eq "nothing"} {
                # Rewrite this entire clause to be negated.
                set isNegated true
                lset pattern $i "/any/"
            } else {
                # Rewrite subsequent instances of this variable name /x/
                # (in joined clauses) to be bound $x.
                if {[string range $varName 0 2] eq "..."} {
                    set varName [string range $varName 3 end]
                }
                lappend varNamesWillBeBound $varName
            }
        } elseif {[__startsWithDollarSign $term]} {
            lset pattern $i [uplevel 2 [list subst $term]]
        }
    }

    if {$isNegated} {
        set negateBody [list if {[llength $__results] == 0} $body]
        return [list \
            [list when the collected results for $pattern are /__results/ \
                $negateBody with environment] \
            $varNamesWillBeBound $whenOptions]
    } else {
        return [list \
            [list when {*}$pattern $body with environment] \
            $varNamesWillBeBound $whenOptions]
    }
}
proc When {args} {
    set body [lindex $args end]
    set sourceInfo [info source $body]

    set args [lreplace $args end end]

    set isAfterAmpersand false
    set isNonCapturing false
    set isSerially false
    set keepMs 0
    set whenKind "normal"
    set sayAtomicMode "inherit"
    set atomicKey ""
    set hasKey false
    set hasOn false
    set on ""
    set saveHold false
    set isDetached false

    set pattern [list]
    for {set i 0} {$i < [llength $args]} {incr i} {
        set term [lindex $args $i]
        if {$isAfterAmpersand} {
            # Let the nested When handle arguments in the rest of the
            # patterns later.
            lappend pattern $term
        } elseif {$term eq "&"} {
            set isAfterAmpersand true
            lappend pattern $term
        } elseif {$term eq "-noncapturing"} {
            set isNonCapturing true
        } elseif {$term eq "-serially"} {
            set isSerially true
        } elseif {$term eq "-keep"} {
            incr i; set keep [lindex $args $i]
            set keepMs [string range $keep 0 end-2]
            if {![string match {*ms} $keep] ||
                ![string is integer -strict $keepMs] || $keepMs < 0} {
                error "When: invalid keep value: $keep"
            }
        } elseif {$term eq "-nonatomically"} {
            if {$whenKind ne "normal"} {
                error "When: cannot combine -nonatomically with -$whenKind"
            }
            set whenKind "nonatomic"
        } elseif {$term eq "-converged"} {
            if {$whenKind ne "normal"} {
                error "When: cannot combine -converged with -$whenKind"
            }
            set whenKind "converged"
        } elseif {$term eq "-init"} {
            if {$sayAtomicMode ne "inherit"} {
                error "When: cannot combine -init with -$sayAtomicMode"
            }
            set sayAtomicMode "init"
        } elseif {$term eq "-next"} {
            if {$sayAtomicMode ne "inherit"} {
                error "When: cannot combine -next with -$sayAtomicMode"
            }
            set sayAtomicMode "next"
        } elseif {$term eq "-key"} {
            incr i
            set atomicKey [lindex $args $i]
            set hasKey true
        } elseif {$term eq "-on"} {
            incr i
            set on [lindex $args $i]
            set hasOn true
        } elseif {$term eq "-save"} {
            set saveHold true
        } elseif {$term eq "-detached"} {
            set isDetached true
        } else {
            lappend pattern $term
        }
    }

    if {($hasKey || $hasOn || $saveHold) && $sayAtomicMode ne "init" && $sayAtomicMode ne "next"} {
        error "When: -key/-on/-save can only be used with -init or -next"
    }
    if {$isDetached && $sayAtomicMode ne "init"} {
        error "When: -detached can only be used with -init"
    }
    if {$sayAtomicMode eq "init" && ($isDetached || $saveHold)} {
        set sayAtomicMode "init-detached"
    }

    if {$isNonCapturing} {
        set envStack {}
    } else {
        set envStack [uplevel captureEnvStack]
    }

    if {$isSerially} {
        # Serial prologue: find this When itself; see if that
        # statement ref has any match children that are incomplete. If
        # so, then die.
        set prologue {
            if {[__whenOfCurrentMatchIncompleteChildMatchesCount] > 1} {
                return
            }
        }
        set body "$prologue\n$body"
    }

    set whenOptions {}
    if {$whenKind eq "converged"} {
        set whenOptions [list -converged]
    } elseif {$whenKind eq "nonatomic"} {
        set whenOptions [list -nonatomically]
    }

    lassign [desugarWhen $pattern $body $whenOptions] statement boundVars whenOptions
    if {$whenOptions ne {}} {
        # No `&` join consumed the option: attach it as a metadata frame on
        # this leaf When so the C runtime knows its WhenKind.
        set opt [lindex $whenOptions 0]
        if {$opt eq "-converged"} {
            lappend envStack [list __whenKind converged]
        } elseif {$opt eq "-nonatomically"} {
            lappend envStack [list __whenKind nonatomic]
        }
    }
    lappend statement $envStack

    set rawKey $atomicKey
    if {$hasOn || $saveHold} {
        if {!$hasOn} {
            set on [uplevel 1 {expr {[info exists this] ? $this : "<unknown>"}}]
        }
        set atomicKey [list $on {*}$rawKey]
    }

    if {$saveHold} {
        Notify: save hold on $on with key $rawKey clause $statement
    }

    tailcall SayWithSource {*}$sourceInfo \
        $keepMs $sayAtomicMode $atomicKey {} \
        {*}$statement
}
proc Subscribe: {args} {
    set pattern [lrange $args 0 end-1]
    set body [lindex $args end]

    set sourceInfo [info source $body]
    set envStack [uplevel captureEnvStack]

    tailcall SayWithSource {*}$sourceInfo \
        0 nonatomic {} {} \
        subscribe {*}$pattern $body with environment $envStack
}
proc Notify: {args} {
    NotifyImpl {*}$args
}
proc On {event args} {
    if {$event eq "unmatch"} {
        set body [lindex $args 0]
        set envStack [uplevel captureEnvStack]
        Destructor [list applyBlock $body $envStack]
    } else {
        error "On: Unknown '$event' (called with: [string range $args 0 50]...)"
    }
}

# Synchronous, sampling query of the db. Returns a list of dicts where
# each dict is a statement matching the pattern.
#
# Query! is like QuerySimple! but with added support for & joins, and
# it'll automatically also query the claimized pattern (the pattern
# with `/someone/ claims` prepended).
proc Query! {args} {
    # HACK: this (parsing &s and filling resolved vars) is mostly
    # copy-and-pasted from When.

    set isAtomically false

    # TODO: refactor common logic out? is it worth it?

    set pattern [list]
    set varNamesWillBeBound [list]
    set isNegated false
    for {set i 0} {$i < [llength $args]} {incr i} {
        set term [lindex $args $i]
        if {$term eq "&"} {
            set remainingPattern [lrange $args $i+1 end]
            # pattern is already built up correctly before the &
            for {set j 0} {$j < [llength $remainingPattern]} {incr j} {
                set remainingTerm [lindex $remainingPattern $j]
                if {[regexp {^/([^/ ]+)/$} $remainingTerm -> remainingVarName] &&
                    $remainingVarName in $varNamesWillBeBound} {
                    lset remainingPattern $j \$$remainingVarName
                }
            }
            break

        } elseif {$term eq "-atomically"} {
            set isAtomically true

        } elseif {[set varName [__scanVariable $term]] != 0} {
            if {[__variableNameIsNonCapturing $varName]} {
            } elseif {$varName eq "nobody" || $varName eq "nothing"} {
                set isNegated true
                lset args $i "/any/"
            } else {
                # Rewrite subsequent instances of this variable name /x/
                # (in joined clauses) to be bound $x.
                if {[string range $varName 0 2] eq "..."} {
                    set varName [string range $varName 3 end]
                }
                lappend varNamesWillBeBound $varName
            }

            lappend pattern $term

        } elseif {[__startsWithDollarSign $term]} {
            lappend pattern [uplevel subst $term]
        } else {
            lappend pattern $term
        }
    }

    if {[llength $pattern] >= 2 && ([lindex $pattern 1] eq "claims" ||
                                    [lindex $pattern 1] eq "wishes")} {
        set results0 [QuerySimple! $isAtomically {*}$pattern]
    } else {
        # If the pattern doesn't already have `claims` or `wishes` in
        # second position, then automatically query for the claimized
        # version of the pattern as well.
        set results0 [concat [QuerySimple! $isAtomically {*}$pattern] \
                          [QuerySimple! $isAtomically /someone/ claims {*}$pattern]]
    }

    if {$isNegated} {
        if {[llength $results0] > 0} {
            set results0 {}
        } else {
            set results0 {{}}
        }
    }

    if {![info exists remainingPattern]} {
        return $results0
    }

    set results [list]
    foreach result0 $results0 {
        dict with result0 {
            foreach result [Query! {*}[if $isAtomically [list -atomically] else list] \
                                {*}$remainingPattern] {
                lappend results [dict merge $result0 $result]
            }
        }
    }
    return $results
}

# Synchronous, sampling query of the db. Throws unless there is
# exactly 1 statement result. Returns a dict whose keys are bound keys
# from the pattern and whose values are corresponding terms from the
# statement.
#
# Use like this:
#
#    Claim the dog is cool
#    sleep 0.5
#    puts [dict get [QueryOne! the dog is /val/] val] ;# -> cool
#
proc QueryOne! {args} {
    set pattern [list]
    for {set i 0} {$i < [llength $args]} {incr i} {
        set arg [lindex $args $i]
        if {$arg eq "-default"} {
            incr i
            set default [lindex $args $i]
        } else {
            lappend pattern $arg
        }
    }

    set results [Query! {*}$pattern]
    if {[llength $results] == 0 && [info exists default]} {
        return $default
    }
    if {[llength $results] != 1} {
        error "QueryOne! of ($args) had [llength $results] results. Should be one result!"
    }

    if {{/./} in $pattern} {
        return [dict get [lindex $results 0] .]
    }
    return [lindex $results 0]
}

# Sort of like QueryOne!, but introduces the bindings directly into
# caller scope. Unlike Expect!, this samples the db once and errors
# unless there is exactly one result.
proc Require! {args} {
    dict for {k v} [QueryOne! {*}$args] {
        uplevel 1 [list set $k $v]
    }
}

# Sort of like QueryOne!, but picks an arbitrary result if >1 result,
# and introduces the bindings directly into caller scope. The matched
# statement's destructors are inherited by the current match, so Wishes/Whens
# created after Expect! retain them until those descendants have dissipated.
#
#     Expect! the dog is /val/
#     puts $val ;# -> cool
#
# Also polls and retries if there are 0 results.
proc Expect! {args} {
    while true {
        set results [Query! {*}$args]
        if {[llength $results] == 0} {
            sleep 0.1
            continue
        }

        set result [lindex $results 0]
        if {[dict exists $result __ref] && [__currentMatchRef] ne ""} {
            set ref [dict get $result __ref]
            try {
                CurrentMatchInheritStatementDestructors! $ref
            } on error e {
                # The sampled statement dissipated before we could inherit
                # its destructors.
                # Query again rather than returning bindings from a stale
                # result.
                continue
            }
        }
        break
    }

    dict for {k v} $result {
        uplevel 1 [list set $k $v]
    }
}
proc ForEach! {args} {
    set body [lindex $args end]
    set pattern [lreplace $args end end]

    set results [Query! {*}$pattern]
    upvar __result result
    foreach result $results {
        if {[dict exists $result __ref]} {
            set ref [dict get $result __ref]
            try {
                StatementAcquire! $ref
            } on error e {
                continue
            }
        }

        # This is so that the filename/linenum information in $body is
        # preserved at the caller level.
        upvar __body __body; set __body $body

        set code [catch {uplevel {dict with __result $__body}} \
                      ret opts]

        if {[dict exists $result __ref]} {
            StatementRelease! $ref
        }

        if {$code == 2} {
            # TCL_RETURN: the body did an early return; propagate it
            # to the caller of ForEach!
            return -code return $ret
        } elseif {$code == 1} {
            # TCL_ERROR: an error occurred; preserve the original
            # stack trace.
            return -code error -errorinfo [dict get $opts -errorinfo] $ret
        }
        # code == 0: normal completion; continue to next iteration.
    }
}

set ::thisNode [info hostname]
# TODO: Save ::thisNode and check if it's changed.

if {[__isTracyEnabled]} {
    set tracyCid "tracy_$pid"
    set ::tracyLib "<C:$tracyCid>"
    set tracySo "/tmp/$tracyCid.so"
    proc tracyCompile {} {tracyCid} {
        # We should only compile this once, then load the same library
        # everywhere in Folk (no matter what thread).
        set tracyCpp [C++]
        $tracyCpp cflags -std=c++20 -I./vendor/tracy/public
        $tracyCpp include <string.h>
        $tracyCpp include "tracy/TracyC.h"
        $tracyCpp proc init {} void {
            fprintf(stderr, "Tracy on\n");
        }
        $tracyCpp proc message {char* x} void {
            TracyCMessage(x, strlen(x));
        }

        $tracyCpp proc frameMark {} void {
            TracyCFrameMark;
        }
        $tracyCpp proc makeString {char* x} uint8_t* {
            return (uint8_t *)strdup(x);
        }
        $tracyCpp proc frameMarkNamed {uint8_t* str} void {
            TracyCFrameMarkNamed((char *)str);
        }
        $tracyCpp proc frameMarkStart {uint8_t* str} void {
            TracyCFrameMarkStart((char *)str);
        }
        $tracyCpp proc frameMarkEnd {uint8_t* str} void {
            TracyCFrameMarkEnd((char *)str);
        }
        $tracyCpp proc plot {uint8_t* str double val} void {
            TracyCPlot((char *)str, val);
        }

        $tracyCpp proc setThreadName {char* name} void {
            TracyCSetThreadName(strdup(name));
        }
        $tracyCpp code {
            #define __ZONE_CTX_MAX 16
            __thread TracyCZoneCtx __zoneCtxs[__ZONE_CTX_MAX];
            __thread int __zoneCtxIdx;
        }
        $tracyCpp proc zoneBegin {} void {
            Jim_Obj* scriptObj = interp->evalFrame->scriptObj;
            const char* sourceFileName;
            int sourceLineNumber;
            if (Jim_ScriptGetSourceFileName(interp, scriptObj, &sourceFileName) != JIM_OK) {
                sourceFileName = "<unknown>";
            }
            if (Jim_ScriptGetSourceLineNumber(interp, scriptObj, &sourceLineNumber) != JIM_OK) {
                sourceLineNumber = -1;
            }
            Jim_CallFrame *frame = interp->framePtr->parent->parent;
            const char *fnName = NULL;
            if (frame != NULL && frame->argv != NULL) {
                fnName = Jim_String(frame->argv[0]);
            }
            uint64_t loc = ___tracy_alloc_srcloc((uint32_t) sourceLineNumber,
                                                 sourceFileName, strlen(sourceFileName),
                                                 fnName != NULL ? fnName : "<unknown>",
                                                 fnName != NULL ? strlen(fnName) : strlen("<unknown>"),
                                                 0);
            if (__zoneCtxIdx >= __ZONE_CTX_MAX) {
                fprintf(stderr, "tracy: zone stack overflow (max %d)\n", __ZONE_CTX_MAX);
                exit(1);
            }
            __zoneCtxs[__zoneCtxIdx++] = ___tracy_emit_zone_begin_alloc(loc, 1);
        }
        $tracyCpp proc zoneName {char* name} void {
            if (__zoneCtxIdx > 0) {
                ___tracy_emit_zone_name(__zoneCtxs[__zoneCtxIdx - 1], name, strlen(name));
            }
        }
        $tracyCpp proc zoneEnd {} void {
            if (__zoneCtxIdx <= 0) {
                fprintf(stderr, "tracy: zone stack underflow\n");
                exit(1);
            }
            ___tracy_emit_zone_end(__zoneCtxs[--__zoneCtxIdx]);
        }
        return [$tracyCpp compile $tracyCid]
    }
    proc tracyTryLoad {} {tracySo} {
        if {![file exists $tracySo]} {
            return false
        }
        $::tracyLib init
        rename ::tracy ""
        rename $::tracyLib ::tracy
        return true
    }

    if {[__threadId] == 0} {
        set tracyTemp [tracyCompile]
        $tracyTemp init
        rename $tracyTemp ::tracy
    } else {
        proc ::tracy {args} {
            # HACK: We pretty much just throw away all tracing calls
            # until tracy is loaded.
            if {[tracyTryLoad]} {
                ::tracy {*}$args
            }
        }
    }

} else {
    proc ::tracy {args} {}
}

source "lib/python.tcl"

set ::isLaptop [expr {$::tcl_platform(os) eq "darwin" ||
                      ([info exists ::env(XDG_SESSION_TYPE)] &&
                       $::env(XDG_SESSION_TYPE) ne "tty")}]
