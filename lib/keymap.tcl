namespace eval keymap {
    # Pure-Tcl Linux evdev keymap loader & resolver.
    # Uses bundled keymaps (e.g. lib/keymaps/us.map) or `ckbcomp` (from
    # console-setup) for other layouts — never touches /dev/tty0 or dumpkeys.

    if {[info script] ne ""} {
        variable scriptDir [file dirname [file normalize [info script]]]
    } else {
        variable scriptDir [file normalize "lib"]
    }

    variable modWeights {
      Shift 1
      AltGr 2
      Control 4
      Alt 8
    }

    variable _modNames {
      plain 0
      shift 1
      altgr 2
      control 4
      alt 8
    }

    variable _symToChar [dict create \
        space " " exclam "!" quotedbl "\"" numbersign "#" dollar "\$" \
        percent "%" ampersand "&" apostrophe "'" parenleft "(" parenright ")" \
        asterisk "*" plus "+" comma "," minus "-" period "." slash "/" \
        zero "0" one "1" two "2" three "3" four "4" \
        five "5" six "6" seven "7" eight "8" nine "9" \
        colon ":" semicolon ";" less "<" equal "=" greater ">" question "?" \
        at "@" bracketleft "\[" backslash "\\" bracketright "\]" \
        asciicircum "^" underscore "_" grave "`" \
        braceleft "\{" bar "|" braceright "\}" asciitilde "~"]
    foreach _c {a b c d e f g h i j k l m n o p q r s t u v w x y z
                A B C D E F G H I J K L M N O P Q R S T U V W X Y Z} {
        dict set _symToChar $_c $_c
    }
    unset _c

    variable _charToSym [dict create]
    dict for {_sym _ch} $_symToChar {
        dict set _charToSym $_ch $_sym
    }
    unset _sym _ch

    proc _fillRange {range} {
        lassign [split $range -] from to
        if {$to eq ""} {return $from}

        set out [list]
        for {set i $from} {$i <= $to} {incr i} {
            lappend out $i
        }
        return $out
    }

    # Parse a single keymap token into {ksym char}, or {} for VoidSymbol/NoSymbol.
    # Handles both symbolic Linux console names (e.g. `one`, `+a`, `Control_b`)
    # and Unicode tokens emitted by `ckbcomp` (e.g. `U+0061`, `+U+0041`, `U+00e4`).
    proc _parseToken {token} {
        variable _symToChar
        variable _charToSym

        if {[string index $token 0] eq "+"} {
            set token [string range $token 1 end]
        }
        if {$token eq "" || $token eq "VoidSymbol" || $token eq "NoSymbol"} {
            return {}
        }

        if {[regexp -nocase {^U\+([0-9a-f]+)$} $token -> hex]} {
            set cp [expr {"0x$hex"}]
            if {$cp == 0} { return {} }
            if {($cp >= 32 && $cp < 127) || $cp >= 160} {
                set ch [format %c $cp]
                if {[dict exists $_charToSym $ch]} {
                    return [list [dict get $_charToSym $ch] $ch]
                }
                return [list $token $ch]
            }
            return [list $token ""]
        }

        if {[dict exists $_symToChar $token]} {
            return [list $token [dict get $_symToChar $token]]
        }
        return [list $token ""]
    }

    proc parse {text} {
        variable _modNames

        set ksyms [dict create]
        set chars [dict create]
        set mods [_fillRange 0-15]

        foreach rawLine [split $text "\n"] {
            regsub {#.*$} $rawLine "" line
            set line [string trim $line]
            if {$line eq ""} continue

            set tokens [regexp -all -inline {\S+} $line]
            set head [lindex $tokens 0]

            if {$head eq "keymaps"} {
                set map [split [lindex $tokens 1] ,]
                set mods [concat {*}[lmap r $map {_fillRange $r}]]
                continue
            }

            if {$head eq "keycode" && [lindex $tokens 2] eq "="} {
                set code [lindex $tokens 1]
                set modi 0
                foreach tok [lrange $tokens 3 end] {
                    set mod [lindex $mods $modi]
                    incr modi
                    if {$mod eq "" || $mod >= 16} continue

                    set parsed [_parseToken $tok]
                    if {$parsed eq ""} continue
                    lassign $parsed sym ch
                    dict set ksyms "$code $mod" $sym
                    if {$ch ne ""} {
                        dict set chars "$code $mod" $ch
                    } else {
                        dict unset chars "$code $mod"
                    }
                }
                continue
            }

            set ki [lsearch -exact $tokens "keycode"]
            if {$ki > 0 && [lindex $tokens [expr {$ki + 2}]] eq "="} {
                set mod 0
                set supported 1
                foreach m [lrange $tokens 0 [expr {$ki - 1}]] {
                    if {[dict exists $_modNames $m]} {
                        set mod [expr {$mod | [dict get $_modNames $m]}]
                    } else {
                        set supported 0
                        break
                    }
                }
                if {!$supported} continue

                set code [lindex $tokens [expr {$ki + 1}]]
                set tok [lindex $tokens [expr {$ki + 3}]]
                set parsed [_parseToken $tok]
                if {$parsed eq ""} continue
                lassign $parsed sym ch
                dict set ksyms "$code $mod" $sym
                if {$ch ne ""} {
                    dict set chars "$code $mod" $ch
                } else {
                    dict unset chars "$code $mod"
                }
            }
        }

        return [list $ksyms $chars]
    }

    proc _readFile {path} {
        set fp [open $path r]
        try {
            return [read $fp]
        } finally {
            close $fp
        }
    }

    proc _loadViaCkbcomp {name} {
        set args [list -model pc105]
        if {[regexp {^([A-Za-z0-9_+-]+)\(([A-Za-z0-9_+-]+)\)$} $name -> layout variant]} {
            lappend args -layout $layout -variant $variant
        } elseif {[regexp {^[A-Za-z0-9_+-]+$} $name]} {
            lappend args -layout $name
        } else {
            error "keymap: invalid layout name '$name'"
        }
        set out [exec ckbcomp {*}$args]
        if {![string match *keycode* $out]} {
            error "keymap: ckbcomp produced no keycodes for '$name'"
        }
        return [parse $out]
    }

    proc load {name} {
        variable scriptDir

        if {[regexp {^[A-Za-z0-9_-]+$} $name]} {
            set bundled "$scriptDir/keymaps/$name.map"
            if {[file exists $bundled]} {
                return [parse [_readFile $bundled]]
            }
        }

        try {
            return [_loadViaCkbcomp $name]
        } on error e {
            set fallback "$scriptDir/keymaps/us.map"
            if {[file exists $fallback]} {
                puts stderr "keymap: Warning: Could not load keymap '$name' via ckbcomp ($e); falling back to bundled 'us'"
                return [parse [_readFile $fallback]]
            }
            error "keymap: Could not load keymap '$name': $e"
        }
    }

    # takes km, keycode and mod-bitfield, returns [ksym char] tuple
    # char is printable representation of ksym, or "" if unprintable
    proc resolve {km code mod} {
        lassign $km ksyms chars
        set kk "$code $mod"

        if {![dict exists $ksyms $kk]} return
        return [list [dict get $ksyms $kk] [dict getdef $chars $kk ""]]
    }

    proc dump {km} {
        lassign $km ksyms _
        set range 0-15
        puts "keymap $range"
        set mods [_fillRange $range]
        puts $ksyms
        for {set code 1} {$code < 256} {incr code} {
            set out [lmap mod $mods {dict getdef $ksyms "$code $mod" VoidSymbol}]
            puts "keycode $code = [join $out \t]"
        }
    }

    proc destroy {km} {} ;# for compatibility with C impl
    namespace export load parse dump resolve destroy
    namespace ensemble create
}

if {[info exists ::argv0] && $::argv0 eq [info script]} {
    set tkm [keymap load "us"]

    keymap dump $tkm

    for {set i 0} {$i < 15} {incr i} {
        puts "30/$i [keymap resolve $tkm 30 $i]"
    }
    puts "252/0 [keymap resolve $tkm 252 0]"
    foreach code {5 12 27} {
      puts "$code/0 [keymap resolve $tkm $code 0]"
    }
    keymap destroy $tkm
}
