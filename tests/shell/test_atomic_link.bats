#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# helix-tests and helix-screen link through mk/rules.mk's atomic-link: the
# linker writes a temp file beside the target, which is renamed into place only
# on success. Test shards and running apps read the binary while a make
# relinks it, so the path must always hold a complete binary. Each test drives
# the macro, read from mk/rules.mk, with a fake linker in a temp directory.

load helpers

setup() {
    REPO=$(cd "$BATS_TEST_DIRNAME/../.." && pwd)
    W=$BATS_TEST_TMPDIR/w
    mkdir -p "$W/bin"
    sed -n '/^atomic-link = /,/mv -f/p' "$REPO/mk/rules.mk" >"$W/atomic.mk"
    grep -q 'mv -f' "$W/atomic.mk"
    # The fake linker writes its output in two halves with a pause between, and
    # fails before the second half when FAIL=1.
    cat >"$W/fakeld" <<'EOF'
#!/bin/bash
out=""
while [ $# -gt 0 ]; do [ "$1" = -o ] && { out=$2; shift; }; shift; done
printf 'half' >"$out"
sleep "${LDSLEEP:-0}"
[ "${FAIL:-0}" = 1 ] && exit 1
printf 'new' >>"$out"
EOF
    chmod +x "$W/fakeld"
    cat >"$W/Makefile" <<'EOF'
SHELL := /bin/bash
include atomic.mk
bin/prog: FORCE
	@$(call atomic-link,./fakeld in.o,-lfoo) || { echo "link failed"; exit 1; }
FORCE:
EOF
    echo old >"$W/bin/prog"
}

@test "a successful link replaces the binary and leaves no temp file" {
    run make -s -C "$W" bin/prog
    [ "$status" -eq 0 ]
    [ "$(cat "$W/bin/prog")" = halfnew ]
    [ "$(ls -A "$W/bin")" = prog ]
}

@test "the binary holds the old content for the whole link" {
    LDSLEEP=1 make -s -C "$W" bin/prog &
    local m=$! seen=""
    while kill -0 "$m" 2>/dev/null; do
        seen+="$(cat "$W/bin/prog" 2>/dev/null || echo MISSING) "
        sleep 0.1
    done
    wait "$m"
    [ "$(cat "$W/bin/prog")" = halfnew ]
    lacks MISSING "$seen"
    lacks "half " "$seen"
}

@test "a failed link keeps the old binary and removes its temp file" {
    FAIL=1 run make -s -C "$W" bin/prog
    [ "$status" -ne 0 ]
    contains "link failed" "$output"
    [ "$(cat "$W/bin/prog")" = old ]
    [ "$(ls -A "$W/bin")" = prog ]
}

@test "an interrupted link keeps the old binary and removes its temp file" {
    set -m
    LDSLEEP=3 make -s -C "$W" bin/prog &
    local m=$!
    sleep 1
    ls -A "$W/bin" | grep -q '^\.prog\.link\.'
    kill -INT -- "-$m"
    wait "$m" || true
    [ "$(cat "$W/bin/prog")" = old ]
    [ "$(ls -A "$W/bin")" = prog ]
}
