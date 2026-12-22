#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/triage_shard.sh, the per-shard post-mortem the unit sweep runs on a
# shard that failed. It names the failing case from the shard's console log,
# re-runs it alone, alone on one pinned CPU, as the whole shard, and as the
# whole shard pinned, and prints one verdict.
#
# The fake binary lists three cases for the shard (one with a comma, which only
# reaches --input-file intact escaped) and decides each run from FAKE_MODE:
#   alone        VICTIM fails whenever it runs
#   composition  VICTIM fails only after POLLUTER ran in the same process
#   pinned       VICTIM fails only under the fake taskset
#   composition-pinned  both conditions at once
#   hang         every re-run outlives the timeout
#   never        every re-run passes
# The fake taskset reports an affinity list and records the core it pinned to.

load helpers

SCRIPT="scripts/triage_shard.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    DIR="$BATS_TEST_TMPDIR/shards"
    mkdir -p "$DIR"
    FAKE="$BATS_TEST_TMPDIR/fake-tests"
    CALLS="$BATS_TEST_TMPDIR/calls.log"
    export CALLS
    cat > "$FAKE" <<'EOF'
#!/usr/bin/env bash
echo "$* pinned=${FAKE_PINNED:-0}" >> "$CALLS"
input="" listing=0 shard=""
while [ $# -gt 0 ]; do
    case "$1" in
        --input-file) input=$2; shift ;;
        --list-tests) listing=1 ;;
        --shard-index) shard=$2; shift ;;
    esac
    shift
done
if [ "$listing" -eq 1 ]; then
    cat <<'XML'
<?xml version="1.0" encoding="UTF-8"?>
<MatchingTests>
  <TestCase><Name>polluter</Name><SourceInfo><File>tests/unit/test_a.cpp</File><Line>10</Line></SourceInfo></TestCase>
  <TestCase><Name>bystander, with a comma</Name><SourceInfo><File>tests/unit/test_a.cpp</File><Line>20</Line></SourceInfo></TestCase>
  <TestCase><Name>victim</Name><SourceInfo><File>tests/unit/test_b.cpp</File><Line>30</Line></SourceInfo></TestCase>
</MatchingTests>
XML
    exit 0
fi
if [ -n "$input" ]; then
    selected=$(sed -e 's/^"\(.*\)"$/\1/' -e 's/\\\(.\)/\1/g' "$input")
    if ! printf '%s\n' "$selected" | grep -qx victim; then
        echo "No test cases matched '$(head -1 "$input")'"
        exit 2
    fi
else
    selected=$(printf '%s\n' polluter "bystander, with a comma" victim)
fi
has() { printf '%s\n' "$selected" | grep -qx "$1"; }
fail=0
case ${FAKE_MODE:-never} in
    alone) fail=1 ;;
    composition) has polluter && fail=1 ;;
    pinned) [ "${FAKE_PINNED:-0}" = 1 ] && fail=1 ;;
    composition-pinned) has polluter && [ "${FAKE_PINNED:-0}" = 1 ] && fail=1 ;;
    hang) sleep 30 ;;
esac
if [ "$fail" = 1 ]; then
    echo "tests/unit/test_b.cpp:33: FAILED:"
    echo "test cases: 1 | 1 failed"
    exit 1
fi
echo "All tests passed"
exit 0
EOF
    chmod +x "$FAKE"
    TASKSET="$BATS_TEST_TMPDIR/fake-taskset"
    PINS="$BATS_TEST_TMPDIR/pins.log"
    export PINS
    cat > "$TASKSET" <<'EOF'
#!/usr/bin/env bash
if [ "$1" = -cp ]; then
    echo "pid $2's current affinity list: 4-7,9"
    exit 0
fi
[ "$1" = -c ] || exit 64
echo "$2" >> "$PINS"
shift 2
FAKE_PINNED=1 exec "$@"
EOF
    chmod +x "$TASKSET"
    export TRIAGE_TASKSET="$TASKSET"
    unset TRIAGE_CPU TRIAGE_RETRIES TRIAGE_BUDGET TRIAGE_TIMEOUT TRIAGE_DEADLINE FAKE_MODE
    # Two /proc/stat samples in which CPU 4 idled most of the allowed 4-7,9.
    write_stat before 100 100 100 100 100 100
    write_stat after 100 900 180 170 160 150
    export TRIAGE_STAT_BEFORE="$BATS_TEST_TMPDIR/stat.before"
    export TRIAGE_STAT_AFTER="$BATS_TEST_TMPDIR/stat.after"
    write_failing_log
}

# The shard's console log: the victim's header naming a section, the
# section's location (not the case's), and a FAILED line.
write_failing_log() {
    local rule
    rule=$(printf -- '-%.0s' $(seq 79))
    cat > "$DIR/5.log" <<EOF
=== shard 5/12 host=fake nproc=32 git=abc1234 ts=now order=decl seed=0
[spdlog] noise that is not a header
$rule
victim
  a section
$rule
tests/unit/test_b.cpp:31
...............................................................................

tests/unit/test_b.cpp:33: FAILED:
  REQUIRE( icon_h > 0 )
test cases: 3 | 2 passed | 1 failed
EOF
}

# write_stat NAME IDLE2 IDLE4 IDLE5 IDLE6 IDLE7 IDLE9: a /proc/stat with those
# idle counts (CPU 2 lies outside the fake affinity list).
write_stat() {
    local name=$1
    shift
    {
        echo "cpu  1 2 3 4 5 6 7"
        local c
        for c in 2 4 5 6 7 9; do
            echo "cpu$c 10 0 10 $1 0 0 0 0 0 0"
            shift
        done
    } > "$BATS_TEST_TMPDIR/stat.$name"
}

triage() {
    run bash "$SCRIPT" "$FAKE" "$DIR" 5 12 "~[.] ~[slow]" "$@"
}

@test "a case that fails on its own is a real bug, and is the only stage that runs" {
    FAKE_MODE=alone triage
    [ "$status" -eq 0 ]
    contains "verdict: fails alone" "$output"
    contains "alone: failed 3/3" "$output"
    lacks "composition:" "$output"
    [ "$(cat "$DIR/5.failed")" = '"victim"' ]
    contains "repro: $FAKE --input-file $DIR/5.failed" "$output"
    [ ! -e "$PINS" ]
}

# The sweep writes the shard's exit status beside its log. Over 128 is the
# signal that ended the process; an abort from the allocator or a segfault
# outside a case body leaves no FAILED marker in the log, so the status is the
# only thing that says the shard crashed.
@test "a shard that aborted is a crash by its exit status, whether or not a re-run repeats it" {
    printf '=== shard 5/12\nfree(): invalid pointer\n' > "$DIR/5.log"
    echo 134 > "$DIR/5.exit"
    printf 'running victim\n' > "$DIR/5.progress"
    FAKE_MODE=never triage
    contains "the shard crashed: exit 134 (signal 6, SIGABRT)" "$output"
    contains "died inside: victim" "$output"
    contains "verdict: crashed" "$output"
    contains "no re-run reproduced it" "$output"
    lacks "verdict: did not reproduce" "$output"

    FAKE_MODE=composition triage
    contains "the shard crashed: exit 134 (signal 6, SIGABRT)" "$output"
    contains "verdict: fails only in shard composition" "$output"
}

