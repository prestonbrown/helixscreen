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

