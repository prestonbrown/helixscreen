#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build lock (mk/build-lock.mk, scripts/build-lock.sh): a Phase 1 re-exec
# runs Phase 2 under the object directory's exclusive lock, a link takes its
# binary's lock, and a run runs a snapshot of the binary (scripts/bin-snapshot.sh)
# instead of taking any lock. Each test drives the real makefile fragment and
# scripts from a temp tree whose Makefile has the same shape, so no make here
# reaches the tree under test. Every make that may wait runs under timeout, so
# a regression fails the case instead of hanging the run.

bats_require_minimum_version 1.5.0
load helpers

setup() {
    REPO=$(cd "$BATS_TEST_DIRNAME/../.." && pwd)
    W=$BATS_TEST_TMPDIR/w
    mkdir -p "$W/mk" "$W/scripts"
    cp "$REPO/mk/build-lock.mk" "$W/mk/"
    cp "$REPO/scripts/build-lock.sh" "$REPO/scripts/bin-snapshot.sh" "$W/scripts/"
    cat >"$W/Makefile" <<'EOF'
SHELL := /bin/bash
OBJ_DIR ?= obj
include mk/build-lock.mk
now = $$(date +%s.%N)
.PHONY: FORCE all t texe nested par clean run
ifndef _P2
all bin/prog nested par: FORCE
	@exec $(BUILD_LOCK_EXEC) $(MAKE) --no-print-directory _P2=1 $@
clean:
	@$(call build_lock_exec,$(OBJ_DIR),make clean) $(MAKE) --no-print-directory _P2=1 $@
run:
	@$(MAKE) --no-print-directory all
	@sh -c 'echo "app-start $(now) locks $$(find /proc/$$$$/fd -lname "*/.build-lock.*" 2>/dev/null | wc -l)"; \
	  sleep $${APP:-0}; echo "app-end $(now)"' $(RUN_CLOSE)
else
all: bin/prog
bin/prog: FORCE
	@echo "build-start $(now)"; sleep $${HOLD:-0}; echo "build-end $(now)"
	@mkdir -p bin; $(build_lock_link) tmp=bin/.prog.$$$$; \
	  echo "link-start $(now)"; printf 'v%s-' "$${VER:-1}" >"$$tmp"; sleep $${LINK:-0}; \
	  printf 'whole\n' >>"$$tmp"; mv -f "$$tmp" $@; echo "link-end $(now)"
nested: FORCE
	@$(MAKE) --no-print-directory _P2= bin/prog
par: job1 job2
job1 job2:
	@echo "$@-start $(now)"; sleep 2; echo "$@-end $(now)"
clean:
	@echo "clean-start $(now)"; scripts/bin-snapshot.sh sweep bin
endif
texe:
	@$(call run_snapshot,bin/prog) "$$helix_run_bin"
t:
	@$(call run_snapshot,bin/prog) echo "run-start $(now) $$helix_run_bin"; \
	  cat "$$helix_run_bin"; sleep $${RUN:-0}; cat "$$helix_run_bin"; echo "run-end $(now)"
FORCE:
EOF
    command -v flock >/dev/null || skip "flock(1) is not installed"
    unset HELIX_BUILD_LOCK HELIX_BUILD_LOCK_TIMEOUT HELIX_BUILD_LOCK_REPEAT HELIX_BUILD_LOCK_WARNED helix_run_bin
}

# at <file> <word>: the timestamp on the line starting with <word>.
at() { awk -v w="$2" '$1 == w { print $2; exit }' "$1"; }
# not_before <file a> <word a> <file b> <word b>: b's event came no earlier than a's.
not_before() {
    awk -v a="$(at "$1" "$2")" -v b="$(at "$3" "$4")" 'BEGIN { exit !(a != "" && b != "" && b >= a) }' ||
        fail "$4 in $3 came before $2 in $1"
}
# mk: make in the temp tree, given up on after 20 seconds.
mk() { timeout 20 make -s -C "$W" "$@"; }

@test "a second build waits for the first, naming the holder, and starts after it" {
    HOLD=2 mk bin/prog >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.4
    mk bin/prog >"$W/b.out" 2>&1
    wait "$a"
    run cat "$W/b.out"
    [[ "$output" =~ ^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\]\ make:\ make\ bin/prog\ waits\ for\ .build-lock.obj,\ held\ by\ [0-9]+\ \(make\) ]] ||
        fail "no waiting line naming a live holder: $output"
    contains "HELIX_BUILD_LOCK_TIMEOUT" "$output"
    not_before "$W/a.out" link-end "$W/b.out" build-start
}

@test "a build killed outright keeps the lock until its recipe ends" {
    HOLD=3 mk bin/prog >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.5
    # The Phase 2 make: the lock's wrapper execs it, so it holds the lock file.
    local p2
    p2=$(find /proc/[0-9]*/fd -maxdepth 1 -lname "$(cd "$W" && pwd -P)/.build-lock.obj" 2>/dev/null |
        cut -d/ -f3 | while read -r p; do [ "$(cat "/proc/$p/comm")" = make ] && echo "$p"; done | head -n 1)
    [ -n "$p2" ]
    kill -9 "$p2"
    wait "$a" || true
    mk bin/prog >"$W/b.out" 2>&1
    contains "waits for" "$(cat "$W/b.out")"
    sleep 0.2
    not_before "$W/a.out" build-end "$W/b.out" build-start
}

@test "the real makefiles put every build under the lock, runs on a snapshot, and make run's app outside it" {
    local db
    db=$(make_db F=x)
    [ -n "$db" ]
    # recipe <target>: its recipe lines in the make database, as written.
    recipe() { awk -v t="$1:" 'index($0, t) == 1 { on = 1; next } on && /^$/ { on = 0 } on && /^\t/' <<<"$db"; }
    local t
    for t in all build/bin/helix-tests; do
        [ "$(recipe "$t" | grep -c 'exec $(BUILD_LOCK_EXEC) $(MAKE) ')" -eq 2 ] || fail "$t re-execs without the lock"
    done
    for t in moonraker-inspector validate-xml-constants validate-xml-attrs clean clean-tests; do
        recipe "$t" | grep -qF '$(call build_lock_exec,$(OBJ_DIR),' || fail "$t builds without the lock"
    done
    recipe asan-app | grep -qF '$(call build_lock_exec,$(APP_ASAN_OBJ_DIR),' || fail "asan-app builds without the lock"
    recipe tsan-app | grep -qF '$(call build_lock_exec,$(APP_TSAN_OBJ_DIR),' || fail "tsan-app builds without the lock"
    grep -q '^atomic-link = $(build_lock_link) ' <<<"$db" || fail "a link takes no lock"
    grep -q '^build_lock_exec = .*scripts/build-lock.sh exec ' <<<"$db"
    grep -q '^BUILD_LOCK_EXEC = $(call build_lock_exec,$(OBJ_DIR),' <<<"$db"
    for t in t unit-sweep test-slow test-asan-one test-tsan-one; do
        recipe "$t" | grep -qF '$(call run_snapshot,' || fail "$t runs the binary itself, not a snapshot"
    done
    recipe run | grep -qxF '	$(Q)$(MAKE) --no-print-directory all' || fail "make run builds outside the lock"
    recipe run | grep -qxF '	$(Q)$(TARGET) 5>&- 6>&- 7>&- 8>&-' || fail "make run's app keeps the lock's descriptors"
}

@test "a build killed with everything it started frees the lock at once" {
    HOLD=30 mk bin/prog >"$W/a.out" 2>&1 &
    local a=$! holders="" i=0
    while [ -z "$holders" ] && [ "$i" -lt 50 ]; do
        sleep 0.1
        holders=$(find /proc/[0-9]*/fd -maxdepth 1 -lname "$(cd "$W" && pwd -P)/.build-lock.obj" 2>/dev/null | cut -d/ -f3 | sort -u)
        i=$((i + 1))
    done
    [ -n "$holders" ]
    # SIGKILL runs no handler: only the kernel closing each descriptor frees the lock.
    # shellcheck disable=SC2086  # one pid per word
    kill -9 $holders
    wait "$a" || true
    HELIX_BUILD_LOCK_TIMEOUT=2 run mk bin/prog
    [ "$status" -eq 0 ]
    lacks "waits for" "$output"
    contains "link-end" "$output"
}

@test "a dual link also takes the fbdev build's object directory lock, after its own" {
    # The single fbdev build holds its own object directory, fb/obj.
    HOLD=2 mk bin/prog OBJ_DIR=fb/obj >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.4
    mk bin/prog PI_DUAL_LINK=yes FBDEV_BUILD_DIR=fb >"$W/b.out" 2>&1
    wait "$a"
    run cat "$W/b.out"
    contains "bin/prog for fbdev waits for .build-lock.fb_obj" "$output"
    not_before "$W/a.out" link-end "$W/b.out" build-start
}

@test "make run builds under the lock and the app it starts holds none" {
    # The real run recipe builds through a sub-make and closes the lock's descriptors for the app.
    grep -q '^	$(Q)$(MAKE) --no-print-directory all$' "$REPO/mk/rules.mk"
    local close
    close=$(sed -n 's/^	$(Q)$(TARGET) \([0-9>& -]*\)$/\1/p' "$REPO/mk/rules.mk")
    [ -n "$close" ]
    # Started from under a holder, the build passes through and the app still holds nothing.
    run timeout 20 "$W/scripts/build-lock.sh" exec "$W/.build-lock.obj" outer -- \
        make -s -C "$W" run RUN_CLOSE="$close"
    [ "$status" -eq 0 ]
    contains "build-end" "$output"
    contains "locks 0" "$output"
    # A build started while the app runs never waits on it.
    APP=3 mk run RUN_CLOSE="$close" >"$W/a.out" 2>&1 &
    local a=$! i=0
    while ! grep -q app-start "$W/a.out" && [ "$i" -lt 50 ]; do
        sleep 0.1
        i=$((i + 1))
    done
    HELIX_BUILD_LOCK_TIMEOUT=1 run mk bin/prog
    wait "$a"
    [ "$status" -eq 0 ]
    lacks "waits for" "$output"
}

@test "a make reaching the exec point under its own lock does not wait on itself" {
    run mk nested
    [ "$status" -eq 0 ]
    lacks "waits for" "$output"
    contains "build-end" "$output"
}

@test "a run keeps its snapshot across a relink, and both binaries are whole" {
    mk bin/prog >/dev/null 2>&1
    RUN=2 mk t >"$W/run.out" 2>&1 &
    local r=$!
    sleep 0.5
    VER=2 mk bin/prog >"$W/link.out" 2>&1
    lacks "waits for" "$(cat "$W/link.out")"
    wait "$r"
    run cat "$W/run.out"
    [ "$(grep -c '^v1-whole$' <<<"$output")" -eq 2 ] || fail "the run saw another binary: $output"
    [ "$(cat "$W/bin/prog")" = v2-whole ]
    # The run's snapshot and its record are gone with it.
    [ -z "$(find "$W/bin" -name '.prog.run-*')" ] || fail "the run left its snapshot"
    [ -z "$(ls -A "$W/bin/.runs" 2>/dev/null)" ] || fail "the run left its record"
}

@test "a run's snapshot sits beside the binary, so the binary sees its own directory" {
    command -v cc >/dev/null || skip "no C compiler"
    # A program that prints the directory /proc/self/exe names, as the app and helix-tests
    # find their data root, plugins and moonraker-plugin/ from it.
    printf '%s\n' '#include <stdio.h>' '#include <string.h>' '#include <unistd.h>' \
        'int main(void) { char p[4096] = {0}; if (readlink("/proc/self/exe", p, sizeof p - 1) < 0) return 1;' \
        '  *strrchr(p, 47) = 0; printf("exe-dir %s\n", p); return 0; }' >"$W/exe.c"
    mkdir -p "$W/bin"
    cc -o "$W/bin/prog" "$W/exe.c"
    run timeout 20 make -s -C "$W" texe
    [ "$status" -eq 0 ]
    [ "$output" = "exe-dir $(cd "$W/bin" && pwd -P)" ] || fail "the snapshot ran from another directory: $output"
}

@test "make all t runs the shards after Phase 2 has let the lock go" {
    # The real Phase 1 re-exec of all hands Phase 2 that goal alone.
    grep -q '_PARALLEL_CHECKED=1 \$@; \\$' "$REPO/mk/rules.mk"
    grep -q '_PARALLEL_CHECKED=1 -j"\$\$j" \$@; \\$' "$REPO/mk/rules.mk"
    run mk all t
    [ "$status" -eq 0 ]
    contains "run-start" "$output"
    # Run from inside the shards' make, a second build would wait if the lock were still held.
    local t0=$SECONDS
    HOLD=0 RUN=3 mk all t >"$W/a.out" 2>&1 &
    local a=$!
    sleep 1.2
    mk bin/prog >"$W/b.out" 2>&1
    lacks "waits for" "$(cat "$W/b.out")"
    [ $((SECONDS - t0)) -lt 3 ]
    wait "$a"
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
    MAKEFLAGS=" -j3 --jobserver-auth=8,8" mk par >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.6
    local holder_free
    holder_free=$(tokens)
    MAKEFLAGS=" -j3 --jobserver-auth=8,8" mk par >"$W/b.out" 2>&1 &
    local b=$!
    sleep 1
    contains "waits for" "$(cat "$W/b.out")"
    [ "$(tokens)" -eq "$holder_free" ] || fail "the waiting make took a token"
    wait "$a" "$b"
    exec 8>&-
}

@test "a clean waits for a build in its object directory, and keeps a live run's snapshot" {
    # The real clean and clean-tests re-exec under the object directory's lock.
    grep -q 'build_lock_exec,$(OBJ_DIR),make clean) $(MAKE) --no-print-directory _OBJ_LOCKED=1 $@' "$REPO/mk/rules.mk"
    grep -q 'build_lock_exec,$(OBJ_DIR),make clean-tests) $(MAKE) --no-print-directory _OBJ_LOCKED=1 $@' "$REPO/mk/tests.mk"
    grep -q 'scripts/bin-snapshot.sh sweep $(BIN_DIR)' "$REPO/mk/tests.mk"
    mk bin/prog >/dev/null 2>&1
    RUN=3 mk t >"$W/run.out" 2>&1 &
    local r=$!
    HOLD=2 mk bin/prog >"$W/a.out" 2>&1 &
    local a=$!
    sleep 0.5
    mk clean >"$W/b.out" 2>&1
    contains "waits for" "$(cat "$W/b.out")"
    not_before "$W/a.out" link-end "$W/b.out" clean-start
    [ -n "$(find "$W/bin" -name '.prog.run-*')" ] || fail "the clean took a running run's snapshot"
    wait "$a" "$r"
    [ "$(grep -c '^v1-whole$' "$W/run.out")" -eq 2 ]
}

@test "a run with another shell's snapshot in its environment takes its own and leaves that one" {
    mk bin/prog >/dev/null 2>&1
    mkdir -p "$W/outer"
    echo outer-binary >"$W/outer/prog"
    run env helix_run_bin="$W/outer/prog" helix_run_owner=1 timeout 20 make -s -C "$W" t
    [ "$status" -eq 0 ]
    contains "v1-whole" "$output"
    lacks "outer-binary" "$output"
    [ "$(cat "$W/outer/prog")" = outer-binary ] || fail "the run dropped the outer snapshot"
}

@test "a snapshot older than a day goes in any namespace, a dead owner's in this one, and one with no record" {
    mk bin/prog >/dev/null 2>&1
    local ns id
    ns=$(readlink /proc/self/ns/pid | tr -dc 0-9)
    for id in 1_77 "${ns}_999999999" "2_$$"; do
        mkdir -p "$W/bin/.runs/$id"
        ln "$W/bin/prog" "$W/bin/.prog.run-$id"
    done
    ln "$W/bin/prog" "$W/bin/.prog.run-3_5"
    # A record's age is the run's: its hard link shares the binary's times.
    touch -d '2 days ago' "$W/bin/.runs/1_77"
    run "$W/scripts/bin-snapshot.sh" take "$W/bin/prog" $$
    [ "$status" -eq 0 ]
    [ ! -e "$W/bin/.prog.run-1_77" ] && [ ! -e "$W/bin/.runs/1_77" ] || fail "a day-old snapshot of another namespace stayed"
    [ ! -e "$W/bin/.prog.run-${ns}_999999999" ] && [ ! -e "$W/bin/.runs/${ns}_999999999" ] || fail "a dead owner's snapshot stayed"
    [ ! -e "$W/bin/.prog.run-3_5" ] || fail "a snapshot with no record stayed"
    [ -e "$W/bin/.prog.run-2_$$" ] && [ -d "$W/bin/.runs/2_$$" ] || fail "a fresh snapshot of another namespace went"
    [ "$output" = "$W/bin/.prog.run-${ns}_$$" ]
    [ -d "$W/bin/.runs/${ns}_$$" ]
    "$W/scripts/bin-snapshot.sh" drop "$output"
    [ ! -e "$output" ] && [ ! -e "$W/bin/.runs/${ns}_$$" ] || fail "drop left the snapshot or its record"
}

@test "a hard link that keeps failing is tried three times, then copied, and says so" {
    mk bin/prog >/dev/null 2>&1
    mkdir -p "$W/shim"
    printf '#!/bin/sh\necho try >>"%s/ln.log"\nexit 1\n' "$W" >"$W/shim/ln"
    chmod +x "$W/shim/ln"
    PATH=$W/shim:$PATH run --separate-stderr "$W/scripts/bin-snapshot.sh" take "$W/bin/prog" $$
    [ "$status" -eq 0 ]
    [ "$(wc -l <"$W/ln.log")" -eq 3 ]
    contains "copying it for this run" "$stderr"
    [ "$(cat "$output")" = v1-whole ]
}

@test "HELIX_BUILD_LOCK_TIMEOUT fails the wait, takes whole seconds only, and =0 skips the lock" {
    HOLD=3 mk bin/prog >/dev/null 2>&1 &
    local a=$!
    sleep 0.4
    HELIX_BUILD_LOCK_TIMEOUT=1 run mk bin/prog
    [ "$status" -ne 0 ]
    contains "gave up after 1s" "$output"
    lacks "build-start" "$output"
    HELIX_BUILD_LOCK_TIMEOUT=1s run mk bin/prog
    [ "$status" -ne 0 ]
    contains "take whole seconds" "$output"
    HELIX_BUILD_LOCK=0 run mk bin/prog
    [ "$status" -eq 0 ]
    lacks "waits for" "$output"
    wait "$a"
}

@test "the waiting line repeats while the wait goes on" {
    HOLD=3 mk bin/prog >/dev/null 2>&1 &
    local a=$!
    sleep 0.4
    HELIX_BUILD_LOCK_REPEAT=1 run mk bin/prog
    wait "$a"
    [ "$(grep -c 'waits for' <<<"$output")" -ge 2 ] || fail "one waiting line: $output"
    contains "s so far" "$output"
}

@test "a dry run never waits on a build" {
    HOLD=3 mk bin/prog >/dev/null 2>&1 &
    local a=$!
    sleep 0.4
    local t0=$SECONDS
    run timeout 20 make -n -C "$W" bin/prog
    lacks "waits for" "$output"
    [ $((SECONDS - t0)) -lt 2 ]
    wait "$a"
}

@test "with no /proc to keep the lock by, no flock, or a lock file it cannot open: one warning, no lock" {
    # bash 3.2 (macOS) has no BASHPID; without it nothing tells a free descriptor from a lock.
    run env -u BASHPID bash -c '. "$1"; unset BASHPID; build_lock_hold "$2/.build-lock.x" probe; echo rc=$?' _ \
        "$W/scripts/build-lock.sh" "$W"
    contains "no /proc/<pid>/fd to keep the lock by" "$output"
    contains "rc=0" "$output"
    : >"$W/.build-lock.obj"
    chmod 000 "$W/.build-lock.obj"
    if [ ! -w "$W/.build-lock.obj" ]; then
        run mk bin/prog
        [ "$status" -eq 0 ]
        [ "$(grep -c 'building without the build lock' <<<"$output")" -eq 1 ]
        contains "link-end" "$output"
    fi
    chmod 600 "$W/.build-lock.obj"
    mkdir -p "$W/nf"
    local c
    for c in bash date sleep mkdir touch cat head stat grep env awk mv printf find timeout; do
        ln -sf "$(command -v "$c")" "$W/nf/$c"
    done
    local m
    m=$(command -v make)
    PATH=$W/nf run "$m" -s -C "$W" bin/prog
    [ "$status" -eq 0 ]
    [ "$(grep -c 'no flock(1) on PATH' <<<"$output")" -eq 1 ]
    contains "link-end" "$output"
}
