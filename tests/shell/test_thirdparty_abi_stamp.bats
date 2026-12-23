#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Pins the third-party header ABI stamp (mk/patches.mk).

load helpers

setup() {
    cd "$(scratch_tree)" || return 1
}

ABI_MAKEFILES="mk/rules.mk mk/tests.mk mk/bluetooth.mk mk/tools.mk \
mk/display-lib.mk mk/splash.mk mk/watchdog.mk mk/pi-dual-link.mk"

ABI_EXEMPT='dns_resolv|quirc|minilzo|catch_amalgamated|demos'

# Target lines of every rule in those files whose recipe compiles a TU.
compile_rule_targets() {
    awk '
        /^[^\t #]/ && /:/ { target = $0 }
        /-c \$</ && target != "" { print target; target = "" }
    ' $ABI_MAKEFILES
}

@test "every rule compiling a translation unit depends on ABI_STAMP" {
    local missing=""
    while IFS= read -r rule; do
        [[ "$rule" =~ $ABI_EXEMPT ]] && continue
        [[ "$rule" == *'$(ABI_STAMP)'* ]] && continue
        missing="${missing}${rule}"$'\n'
    done < <(compile_rule_targets)
    [ -z "$missing" ] || {
        echo "Compile rules missing \$(ABI_STAMP):"
        echo "$missing"
        false
    }
}

@test "the ABI hash is on the compiler command line, not only in the dependency graph" {
    local db missing=""
    db="$(make_db)"
    for var in CFLAGS CXXFLAGS SUBMODULE_CFLAGS SUBMODULE_CXXFLAGS; do
        printf '%s\n' "$db" | grep -m1 "^${var} :\{0,1\}= " | grep -q -- '-DHELIX_TP_ABI=' \
            || missing="${missing}${var} "
    done
    [ -z "$missing" ] || { echo "flag sets carrying no -DHELIX_TP_ABI: $missing"; false; }
}

@test "a stamp that disagrees with the headers is rewritten at parse time" {
    local sandbox="${BATS_TEST_TMPDIR:-$(mktemp -d)}/abi-stamp"
    rm -rf "$sandbox" && mkdir -p "$sandbox"
    printf 'not-a-hash' > "$sandbox/.thirdparty-abi"

    local hash problems=""
    hash="$(make_db BUILD_DIR="$sandbox" | grep -m1 '^ABI_HASH :=' | cut -d' ' -f3-)"
    [ -n "$hash" ] || problems="ABI_HASH is empty; "
    [ "$(cat "$sandbox/.thirdparty-abi")" = "$hash" ] \
        || problems="${problems}stamp still reads '$(cat "$sandbox/.thirdparty-abi")', want '$hash'"
    [ -z "$problems" ] || { echo "$problems"; false; }
}

write_guard_fixture() {
    local work="$1"
    rm -rf "$work" && mkdir -p "$work"

    sed -n '/^define check_abi_unchanged$/,/^endef$/p' mk/patches.mk > "$work/guard.mk"
    sed -n '/^define record_abi_stamp$/,/^endef$/p' mk/patches.mk >> "$work/guard.mk"
    [ -s "$work/guard.mk" ] || fail "check_abi_unchanged / record_abi_stamp not found in mk/patches.mk"

    printf 'struct S { int a; };' > "$work/tracked.h"
    cat > "$work/Makefile" <<'MK'
Q :=
RED :=
BOLD :=
RESET :=
YELLOW :=
BUILD_DIR := .
ABI_HEADERS := tracked.h
ABI_STAMP := thirdparty-abi
ABI_HASH_CMD = cat /dev/null $(ABI_HEADERS) 2>/dev/null | cksum
$(shell $(ABI_HASH_CMD) > $(ABI_STAMP))
include guard.mk
steady:
	$(call check_abi_unchanged)
	@echo LINKED
flipped:
	@printf 'struct S { int b; int a; };' > tracked.h
	$(call check_abi_unchanged)
	@echo LINKED
recorded:
	@printf 'struct S { int b; int a; };' > tracked.h
	$(call record_abi_stamp)
	$(call check_abi_unchanged)
	@echo LINKED
MK
}

@test "check_abi_unchanged fails when a tracked header changes mid-build" {
    local work="${BATS_TEST_TMPDIR:-$(mktemp -d)}/abi-guard"
    write_guard_fixture "$work"

    local problems=""

    run make -C "$work" steady
    [ "$status" -eq 0 ] || problems="untouched headers were rejected; "
    [[ "$output" == *LINKED* ]] || problems="${problems}steady link did not run; "

    run make -C "$work" flipped
    [ "$status" -ne 0 ] || problems="${problems}changed headers were accepted; "
    [[ "$output" != *LINKED* ]] || problems="${problems}link ran anyway; "
    [[ "$output" == *"changed while this build was running"* ]] \
        || problems="${problems}no explanation for the failure"

    [ -z "$problems" ] || { echo "$problems"; false; }
}
