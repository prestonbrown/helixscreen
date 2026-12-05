#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build lock (mk/build-lock.mk, scripts/build-lock.sh): a Phase 1 re-exec
# runs Phase 2 under the object directory's exclusive lock, a link takes its
# binary's exclusive lock, and a run shares the binary's lock. Each test drives
# the real makefile fragment and script from a temp tree whose Makefile has
# the same shape, so no make here reaches the tree under test.

load helpers

setup() {
    REPO=$(cd "$BATS_TEST_DIRNAME/../.." && pwd)
    W=$BATS_TEST_TMPDIR/w
    mkdir -p "$W/mk" "$W/scripts"
    cp "$REPO/mk/build-lock.mk" "$W/mk/"
    cp "$REPO/scripts/build-lock.sh" "$W/scripts/"
    cat >"$W/Makefile" <<'EOF'
SHELL := /bin/bash
OBJ_DIR ?= obj
include mk/build-lock.mk
now = $$(date +%s.%N)
.PHONY: FORCE run nested par
ifndef _P2
bin/prog nested par: FORCE
	@exec $(BUILD_LOCK_EXEC) $(MAKE) --no-print-directory _P2=1 $@
else
bin/prog: FORCE
	@echo "build-start $(now)"; sleep $${HOLD:-0}; echo "build-end $(now)"
	@mkdir -p bin; $(build_lock_link) echo "link-start $(now)"; sleep $${LINK:-0}; touch $@; echo "link-end $(now)"
nested: FORCE
	@$(MAKE) --no-print-directory _P2= bin/prog
par: job1 job2
job1 job2:
	@echo "$@-start $(now)"; sleep 2; echo "$@-end $(now)"
endif
run:
	@$(call build_lock_shared,bin/prog) echo "run-start $(now)"; sleep $${RUN:-0}; echo "run-end $(now)"
FORCE:
EOF
    command -v flock >/dev/null || skip "flock(1) is not installed"
    unset HELIX_BUILD_LOCK HELIX_BUILD_LOCK_TIMEOUT HELIX_BUILD_LOCK_REPEAT HELIX_BUILD_LOCK_WARNED
}

# at <file> <word>: the timestamp on the line starting with <word>.
at() { awk -v w="$2" '$1 == w { print $2; exit }' "$1"; }
# not_before <file a> <word a> <file b> <word b>: b's event came no earlier than a's.
not_before() {
    awk -v a="$(at "$1" "$2")" -v b="$(at "$3" "$4")" 'BEGIN { exit !(a != "" && b != "" && b >= a) }' ||
        fail "$4 in $3 came before $2 in $1"
}

@test "a second build waits for the first, says so with a timestamp, and starts after it" {
    HOLD=2 make -s -C "$W" bin/prog >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.4
    make -s -C "$W" bin/prog >"$W/b.out" 2>&1
    wait "$a"
    run cat "$W/b.out"
    [[ "$output" =~ ^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\]\ make:\ make\ bin/prog\ waits\ for\ the\ exclusive\ lock ]] ||
        fail "no waiting line: $output"
    not_before "$W/a.out" link-end "$W/b.out" build-start
}

@test "a build killed outright keeps the lock until its recipe ends" {
    HOLD=3 make -s -C "$W" bin/prog >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.5
    # The Phase 2 make, which the owner note names: the lock's wrapper execs it.
    local p2
    p2=$(sed -n 's/.* pid \([0-9]*\),.*/\1/p' "$W/.build-lock.obj.owner")
    [ -n "$p2" ]
    kill -9 "$p2"
    wait "$a" || true
    make -s -C "$W" bin/prog >"$W/b.out" 2>&1
    contains "waits for the exclusive lock" "$(cat "$W/b.out")"
    sleep 0.2
    not_before "$W/a.out" build-end "$W/b.out" build-start
}

@test "a make reaching the exec point under its own lock does not wait on itself" {
    run timeout 10 make -s -C "$W" nested
    [ "$status" -eq 0 ]
    lacks "waits for" "$output"
    contains "build-end" "$output"
}

@test "two runs share the lock" {
    RUN=2 make -s -C "$W" run >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.3
    RUN=2 make -s -C "$W" run >"$W/b.out" 2>&1
    wait "$a"
    lacks "waits for" "$(cat "$W/b.out")"
    awk -v e="$(at "$W/a.out" run-end)" -v s="$(at "$W/b.out" run-start)" 'BEGIN { exit !(s < e) }' ||
        fail "the second run did not overlap the first"
}

@test "a link waits for a run on the old binary" {
    RUN=2 make -s -C "$W" run >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.3
    make -s -C "$W" bin/prog >"$W/b.out" 2>&1
    wait "$a"
    contains "link prog waits for the exclusive lock" "$(cat "$W/b.out")"
    not_before "$W/a.out" run-end "$W/b.out" link-start
}

@test "a run waits for a link in progress" {
    LINK=2 make -s -C "$W" bin/prog >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.5
    make -s -C "$W" run >"$W/b.out" 2>&1
    wait "$a"
    contains "waits for the shared lock" "$(cat "$W/b.out")"
    not_before "$W/a.out" link-end "$W/b.out" run-start
}

@test "a make waiting at the exec point holds no jobserver token" {
    mkfifo "$W/js"
    exec 8<>"$W/js"
    printf 'xx' >&8
    tokens() {
        local n=0
        while read -r -N1 -t 0.05 -u 8 _; do n=$((n + 1)); done
        [ "$n" -eq 0 ] || printf "%${n}s" | tr ' ' x >&8
        echo "$n"
    }
    MAKEFLAGS=" -j3 --jobserver-auth=8,8" make -s -C "$W" par >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.6
    local holder_free
    holder_free=$(tokens)
    MAKEFLAGS=" -j3 --jobserver-auth=8,8" make -s -C "$W" par >"$W/b.out" 2>&1 &
    local b=$!
    sleep 1
    contains "waits for" "$(cat "$W/b.out")"
    [ "$(tokens)" -eq "$holder_free" ] || fail "the waiting make took a token"
    wait "$a" "$b"
    exec 8>&-
}

@test "HELIX_BUILD_LOCK_TIMEOUT fails the wait, and HELIX_BUILD_LOCK=0 skips it" {
    HOLD=3 make -s -C "$W" bin/prog >/dev/null 2>&1 &
    local a=$!
    sleep 0.4
    HELIX_BUILD_LOCK_TIMEOUT=1 run make -s -C "$W" bin/prog
    [ "$status" -ne 0 ]
    contains "gave up after 1s" "$output"
    lacks "build-start" "$output"
    HELIX_BUILD_LOCK=0 run make -s -C "$W" bin/prog
    [ "$status" -eq 0 ]
    lacks "waits for" "$output"
    wait "$a"
}

@test "the waiting line repeats while the wait goes on" {
    HOLD=3 make -s -C "$W" bin/prog >/dev/null 2>&1 &
    local a=$!
    sleep 0.4
    HELIX_BUILD_LOCK_REPEAT=1 run make -s -C "$W" bin/prog
    wait "$a"
    [ "$(grep -c 'waits for' <<<"$output")" -ge 2 ] || fail "one waiting line: $output"
    contains "s so far" "$output"
}

@test "a dry run never waits on a build" {
    HOLD=3 make -s -C "$W" bin/prog >/dev/null 2>&1 &
    local a=$!
    sleep 0.4
    local t0=$SECONDS
    run make -n -C "$W" bin/prog
    lacks "waits for" "$output"
    [ $((SECONDS - t0)) -lt 2 ]
    wait "$a"
}

@test "without flock, or with a lock file it cannot open, one warning and no lock" {
    : >"$W/.build-lock.obj"
    chmod 000 "$W/.build-lock.obj"
    if [ ! -w "$W/.build-lock.obj" ]; then
        run make -s -C "$W" bin/prog
        [ "$status" -eq 0 ]
        [ "$(grep -c 'building without the build lock' <<<"$output")" -eq 1 ]
        contains "link-end" "$output"
    fi
    chmod 600 "$W/.build-lock.obj"
    mkdir -p "$W/nf"
    local c
    for c in bash date sleep mkdir touch cat head stat grep env awk; do
        ln -sf "$(command -v "$c")" "$W/nf/$c"
    done
    local mk
    mk=$(command -v make)
    PATH=$W/nf run "$mk" -s -C "$W" bin/prog
    [ "$status" -eq 0 ]
    [ "$(grep -c 'no flock(1) on PATH' <<<"$output")" -eq 1 ]
    contains "link-end" "$output"
}
