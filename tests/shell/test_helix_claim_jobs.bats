#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `helix-claim jobs`, the -j every build here reads: the jobpool's target when a
# daemon is live, else cores capped by memory. The pool is always a fake.

bats_require_minimum_version 1.5.0
load helpers

CLAIM="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim"

setup() {
    export HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    mkdir -p "$HELIX_CLAIM_DIR"
    unset JOBPOOL
    FAKE="$BATS_TEST_TMPDIR/fake-jobpool"
    export HELIX_JOBPOOL="$FAKE"
}

# fake_pool TARGET AVAILABLE: a jobpool whose daemon is up with these numbers.
# Every call is logged to $FAKE_LOG, so a test can say which commands ran.
fake_pool() {
    export FAKE_LOG="$BATS_TEST_TMPDIR/fake-jobpool.log"
    cat > "$FAKE" <<FAKE_EOF
#!/bin/sh
echo "\$1" >> "\$FAKE_LOG"
case "\$1" in
    ensure) echo /fake/fifo ;;
    target) echo $1 ;;
    status) echo '{"running":true,"pid":1,"target":$1,"available":$2,"consumers":3,"holders":3,"outstanding":5,"last_reset":null}' ;;
    *) exit 2 ;;
esac
FAKE_EOF
    chmod +x "$FAKE"
}

@test "a live pool is the answer, and -v names it" {
    fake_pool 30 4
    run --separate-stderr "$CLAIM" jobs -v
    [ "$status" -eq 0 ]
    [ "$output" = "30" ]
    contains "pool target=30 available=4" "$stderr"
    contains "-> -j30" "$stderr"
    contains "availGB=" "$stderr"
}

@test "without jobpool installed it exits 0 with a sane -j" {
    unset HELIX_JOBPOOL
    unset -f jobpool 2>/dev/null || true
    run --separate-stderr env -u JOBPOOL PATH="$(path_without_jobpool)" "$CLAIM" jobs -v
    [ "$status" -eq 0 ]
    [ "$output" -ge 1 ]
    [ "$output" -le "$(nproc)" ]
    contains "ncpu=$(nproc) " "$stderr"
    contains "-> -j$output" "$stderr"
}

REPO="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"

# The Makefile's JOBS_QUERY shell text, run in a scratch tree whose
# scripts/helix-claim prints $1 (a printf format) and exits $2.
jobs_query_with() {
    local dir="$BATS_TEST_TMPDIR/query" q
    mkdir -p "$dir/scripts"
    printf '#!/bin/sh\nprintf '\''%s'\''\nexit %s\n' "$1" "$2" > "$dir/scripts/helix-claim"
    chmod +x "$dir/scripts/helix-claim"
    q=$(cd "$(scratch_tree)" && env PATH="$(path_without_jobpool)" make --no-print-directory -n \
        --eval 'jq-show: ; $(info JOBS_QUERY:$(JOBS_QUERY))' jq-show 2>/dev/null |
        sed -n 's/^JOBS_QUERY://p')
    [ -n "$q" ]
    (cd "$dir" && sh -c "$q")
}

@test "the Makefile takes helix-claim's -j only when it is one positive integer" {
    local cores
    cores=$(nproc 2>/dev/null || sysctl -n hw.ncpu)
    run jobs_query_with '7\n' 0
    [ "$output" = "7" ]
    # A number and then a failure, as from a script its shell cannot parse:
    # a second word after -jN is a goal to make.
    run jobs_query_with '7\n' 1
    [ "$output" = "$cores" ]
    run jobs_query_with '7\n7\n' 0
    [ "$output" = "$cores" ]
    run jobs_query_with '' 1
    [ "$output" = "$cores" ]
    run jobs_query_with '0\n' 0
    [ "$output" = "$cores" ]
}
