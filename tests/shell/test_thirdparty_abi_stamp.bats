#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Pins the third-party header ABI stamp (mk/patches.mk).
#
# Our objects reach the patched LVGL and libhv headers through -isystem, and
# DEPFLAGS is -MMD, which leaves system headers out of the .d files. Two libhv
# patches add members to hv::TcpClientEventLoopTmpl and hv::WebSocketClient, so
# a change to those headers moves every member after the insertion point while
# every .o in the tree still looks up to date. lib/ is shared between worktrees
# and build/ is not, so the change can also land while a build is running.
#
# Nothing downstream reports the resulting disagreement: the link succeeds, and
# a std::mutex read at the wrong offset locks bytes that were never a mutex -
# which glibc accepts and macOS libc++ rejects with EINVAL. The stamp and the
# link guard are the only things standing between that and a green suite, and
# either is one word in a prerequisite list away from being dropped.

load helpers

setup() {
    cd "$(scratch_tree)" || return 1
}

# Every makefile that compiles a translation unit against these headers. The
# five beyond the app and test trees build their own binaries and archives -
# helix-splash, helix-watchdog, libhelix-display.a, the fbdev variant objects
# and the tools - out of the same sources, so a member offset they disagree
# about is the same defect in a binary that ships.
ABI_MAKEFILES="mk/rules.mk mk/tests.mk mk/bluetooth.mk mk/tools.mk \
mk/display-lib.mk mk/splash.mk mk/watchdog.mk mk/pi-dual-link.mk"

# Self-contained third-party translation units: they include neither our
# headers nor the patched LVGL and libhv types, so no member offset they see
# can disagree with ours.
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

# A stamp prerequisite decides that make reruns the compile; it does not decide
# what the compiler produces. ccache stands between the two, and its depend mode
# keys an entry on the source plus the paths -MMD lists - the set that omits
# these -isystem headers. Without the hash on the command line the rerun resolves
# to the entry built against the previous layout, and the stamp buys nothing.
# Every rule pinned above draws its flags from one of these four variables.
@test "the ABI hash is on the compiler command line, not only in the dependency graph" {
    local db missing=""
    db="$(make_db)"
    for var in CFLAGS CXXFLAGS SUBMODULE_CFLAGS SUBMODULE_CXXFLAGS; do
        printf '%s\n' "$db" | grep -m1 "^${var} :\{0,1\}= " | grep -q -- '-DHELIX_TP_ABI=' \
            || missing="${missing}${var} "
    done
    [ -z "$missing" ] || { echo "flag sets carrying no -DHELIX_TP_ABI: $missing"; false; }
}

# A fixture holding the real ABI_HEADERS definition and the lists it is built
# from, lifted out of mk/patches.mk, over a fake libhv/lvgl/lua tree. Each
# definition runs from its `NAME :=` line to the first line without a trailing
# backslash.
write_hash_fixture() {
    local work="$1"
    rm -rf "$work" && mkdir -p "$work"

    awk '
        /^(LVGL_PATCHED_FILES|LIBHV_PATCHED_FILES|LUA_PATCHED_FILES|ABI_HEADERS) :=/ { r = 1 }
        /^ABI_HASH_CMD = / { print; next }
        r { print; if ($0 !~ /\\$/) r = 0 }
    ' mk/patches.mk > "$work/abi.mk"
    grep -q '^ABI_HEADERS :=' "$work/abi.mk" || fail "ABI_HEADERS not found in mk/patches.mk"
    grep -q '^ABI_HASH_CMD = ' "$work/abi.mk" || fail "ABI_HASH_CMD not found in mk/patches.mk"

    cat > "$work/Makefile" <<'MK'
ifneq ($(MAKELEVEL),0)
$(error the ABI hash fixture must not run inside another make)
endif
LVGL_DIR := lvgl
LIBHV_DIR := libhv
LUA_DIR := lua
PATCH_FILES :=
include abi.mk
print-hash:
	@$(ABI_HASH_CMD)
MK

    # Every tracked source header gets distinct content, so the hash notices
    # any one of them going missing. include/hv/ is left to the case: it is
    # what libhv's build installs.
    local f
    for f in $(make -s -C "$work" -f - print-headers <<'MK'
include Makefile
print-headers:
	@echo $(ABI_HEADERS)
MK
    ); do
        [[ "$f" == */include/hv/* ]] && continue
        mkdir -p "$work/$(dirname "$f")"
        printf 'header %s\n' "$f" > "$work/$f"
    done
}

# A stamp left over from an earlier header revision is what lets stale objects
# look current, so the parse-time hook has to overwrite one that disagrees.
#
# Driven against a private BUILD_DIR. Corrupting the real build/.thirdparty-abi
# would leave it repaired but with a fresh mtime, and every object in the tree
# depends on it - the gate would hand whoever ran it a full rebuild.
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

# A fixture tree carrying the real definitions of the guard and the recorder,
# lifted out of mk/patches.mk. Copies would let the two drift: gutting either
# recipe there has to fail here.
#
#   steady    the headers have not moved since the stamp was written
#   flipped   a header changes under the running build and nothing re-records
#   recorded  a header changes and the build records the new value, the shape a
#             clean checkout takes when it applies its own patches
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

