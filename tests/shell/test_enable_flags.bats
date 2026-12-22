#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# mk/enable-flags.mk, included by a scratch Makefile that defaults one flag and
# tests it the way the real makefiles do.

load helpers

REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    export JOBPOOL=0
    unset ENABLE_FEATURE
    T="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$T"
    cat >"$T/Makefile" <<MK
include $REPO_ROOT/mk/enable-flags.mk
ENABLE_FEATURE ?= yes
ifeq (\$(ENABLE_FEATURE),yes)
STATE := on
else
STATE := off
endif
show:
	@echo "\$(STATE)"
MK
    cd "$T" || return 1
}

feature() {
    run make -s show "$@"
}

# "refused" stops the build and names the flag and the value, quotes and all.
@test "a flag value reads as on or off in any case, anything else stops the build" {
    feature
    [ "$output" = on ] || fail "unset: $output"
    local v want
    while IFS='|' read -r v want; do
        feature "ENABLE_FEATURE=$v"
        if [ "$want" = refused ]; then
            [ "$status" -ne 0 ] && [[ "$output" == *"ENABLE_FEATURE=$v is not a yes/no value"* ]] || fail "'$v': $output"
        else
            [ "$status" -eq 0 ] && [ "$output" = "$want" ] || fail "'$v' read as $output"
        fi
    done <<'EOF'
1|on
yes|on
true|on
on|on
YES|on
True|on
ON|on
0|off
no|off
false|off
off|off
NO|off
Off|off
|off
maybe|refused
o''n|refused
EOF
}
