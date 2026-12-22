#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# test-host-run.sh serializes jobs on the remote workdir (scripts/test-host-run.sh).
#
# A job resets the checkout and rebuilds in $WORKDIR on the container host, so
# two runs in that tree corrupt each other. The remote half of the script
# therefore takes an flock on the host before touching anything, and a second
# run waits, printing who holds the lock and since when. A build orphaned in
# the container by a run whose ssh side died holds no lock at all, so the
# run also polls the container for a live make before touching git.
#
# These tests stub ssh so the remote heredoc runs locally, and stub git,
# sudo and docker so nothing leaves the sandbox and no build runs; what is
# under test is the lock protocol itself. HELIX_TEST_LOCK_DIR points the lock at
# the per-test sandbox, the same way HELIX_TEST_WORKDIR and TMPDIR do.
#
# The tsan cases pin that job's make target and its refusal to call a run with
# no test output clean; the last case pins that a stop returns every pool token
# the job's make holds, which needs GNU make 4.2 or later.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
SCRIPT="$WORKTREE_ROOT/scripts/test-host-run.sh"

# snippets <function>...: what those snippet functions of test-host-run.sh
# print, the shell the test host is sent, run from the script's own text.
snippets() {
    (
        STOP_PROCS_LIB="$WORKTREE_ROOT/scripts/lib/stop_procs.sh"
        eval "$(awk -v want=" $* " '
            match($0, /^[a-z_]+_snippet\(\) \{$/) { n = substr($0, 1, index($0, "(") - 1); f = index(want, " " n " ") > 0 }
            f { print }
            f && /<<.SNIPPET.$/ { h = 1; next }
            h && /^SNIPPET$/ { h = 0; next }
            f && !h && /^}$/ { f = 0 }' "$SCRIPT")"
        for fn in "$@"; do "$fn"; done
    )
}

setup() {
    load helpers
    load test_host_run_drop
    # A land-gate running this file marks its own test-host runs as a gate's;
    # each case here decides that for itself.
    unset HELIX_TEST_GATE HELIX_TEST_GATE_PRIORITY
    export HELIX_TEST_HOST=testhost.invalid
    export HELIX_TEST_LOCK_DIR="$BATS_TEST_TMPDIR"
    export TMPDIR="$BATS_TEST_TMPDIR"
    export HELIX_TEST_WORKDIR="$BATS_TEST_TMPDIR/work/helixscreen"
    export MOCK_DOCKER_LOG="$BATS_TEST_TMPDIR/docker.log"
    export HELIX_TEST_WATCHDOG_POLL_SECS=0.2
    # No jobpool on the test host unless a test installs the fake below.
    export HELIX_TEST_JOBPOOL="$BATS_TEST_TMPDIR/no-jobpool"
    # No ZFS on the test host unless a test installs the fake below.
    export HELIX_TEST_ARC_PARAM="$BATS_TEST_TMPDIR/no-zfs/zfs_arc_max"
    export HELIX_TEST_ARC_SYS_FREE="$BATS_TEST_TMPDIR/no-zfs/zfs_arc_sys_free"
    export HELIX_TEST_ARC_MARK="$BATS_TEST_TMPDIR/arc-mark"
    # mutate runs in a checkout per tree beside the mirrors; this one already
    # exists, so no case here copies one (test_test_host_run_seed.bats does).
    export HELIX_TEST_TREES_HOST="$BATS_TEST_TMPDIR/host/trees"
    mkdir -p "$BATS_TEST_TMPDIR/host/mutate/tree-x/.git"

    # ssh [-o opt]... <host> bash -se: drop the options and the host, and run
    # the heredoc locally.
    mock_command_script ssh '
while [ $# -gt 0 ]; do
    case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac
done
shift; exec "$@"'
    # sudo -n <cmd>: plain passthrough.
    mock_command_script sudo 'shift; exec "$@"'
    # The three local git calls: identity and the is-it-pushed check. A fake
    # sha keeps the test green on an unpushed HEAD.
    mock_command_script git '
case "$*" in
    "rev-parse HEAD") echo 0123456789abcdef0123456789abcdef01234567 ;;
    "rev-parse --short HEAD") echo 0123456 ;;
    "rev-parse --show-toplevel") echo "$BATS_TEST_TMPDIR/tree-x" ;;
    "branch -r --contains "*) echo origin/fake ;;
    *) echo "unhandled git call: $*" >&2; exit 1 ;;
esac'
    # docker: enough behavior for the container checks, and an exec that
    # records instead of running, so no git or make ever executes; the
    # mutate_diff exec also prints the verdict a finished run ends with. The pgrep
    # probe is stateful when MOCK_PGREP_HITS names a file: the first poll
    # reports a running make, later polls report none, and the file counts
    # the polls. Without the knob every poll reports no make.
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    start) exit 0 ;;
    inspect) [ -n "${MOCK_MOUNTS:-}" ] && echo "$MOCK_MOUNTS" ;;
    exec)
        case "$*" in
            *helix-job-kill*)
                # Stopping a job: run the container half here, against the
                # local /proc, so it stops what the job left running.
                echo "$*" >> "${MOCK_KILL_LOG:-/dev/null}"
                while [ "$1" != sh ]; do shift; done
                s=$3; shift 3
                exec sh -c "$s" "$@" ;;
            *pgrep*)
                [ -n "${MOCK_PGREP_LOG:-}" ] && echo "$*" >> "$MOCK_PGREP_LOG"
                if [ -n "${MOCK_PGREP_HITS:-}" ]; then
                    n=$(cat "$MOCK_PGREP_HITS" 2>/dev/null || echo 0)
                    n=$((n + 1))
                    echo "$n" > "$MOCK_PGREP_HITS"
                    [ "$n" -eq 1 ] && exit 0
                fi
                exit 1
                ;;
            *"base64 -d | sh"*)
                echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"
                [ -z "${MOCK_CONTAINER_MEM_KB:-}" ] || echo "$MOCK_CONTAINER_MEM_KB"
                ;;
            *mutate_diff*)
                echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"
                echo "VERDICT: CLEAN"
                ;;
            *MOCK-JOB*)
                # A job that outlives a dropped link: its first line drops
                # the link that relays it (MOCK_SSH_DROP_AFTER), and it ends
                # only once the run has reconnected.
                echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"
                echo job-start
                for _ in $(seq 1 600); do [ -e "$MOCK_SSH_RECONNECTED" ] && break; sleep 0.05; done
                [ -e "$MOCK_SSH_RECONNECTED" ] || { echo job-never-reconnected; exit 9; }
                echo job-done; exit 3
                ;;
            *MOCK-SIGTERM*) exit 143 ;;
            *) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG" ;;
        esac ;;
    *) echo "unhandled docker call: $*" >&2; exit 1 ;;
esac
exit 0'
}

# Pins the --commit lock name: directory overridable, file named after the
# checkout with the helix-zeus-run- prefix, the one name every client of that
# checkout takes. If the script renames it, these tests must follow on purpose.
lock_file() {
    printf '%s/helix-zeus-run-%s.lock\n' "$HELIX_TEST_LOCK_DIR" "$(basename "$HELIX_TEST_WORKDIR")"
}

# The run's lock is free, or comes free within 20s. The lock is not free the
# instant the client exits: its holder is a shell on the host that lets go
# once it reads the client's input closing, and the job's watchdog takes the
# lock again for its last sweep up to one poll after the job ends. A lock
# that stays held is a real leak, and fails here.
lock_released() {
    flock -w 20 "$(lock_file)" true
}

wait_for_file() { # <path>
    local _
    for _ in $(seq 1 200); do [ -e "$1" ] && return 0; sleep 0.05; done
    return 1
}

wait_for_line() { # <substring> <file>
    local _
    for _ in $(seq 1 200); do grep -qF "$1" "$2" 2>/dev/null && return 0; sleep 0.05; done
    return 1
}

@test "a solo run takes the workdir lock, records itself, and releases it" {
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    # No contention: the run never announces a holder other than itself.
    lacks "busy:" "$output"

    wait_for_line "held by pid" "$(lock_file)"
    grep -Eq 'held by pid [0-9]+: test 0123456 since ' "$(lock_file)"

    # The lock is advisory state, not liveness: the file outlives the run,
    # but nothing keeps holding it.
    lock_released

    # Successive runs rewrite the holder line rather than appending.
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    [ "$(wc -l < "$(lock_file)")" -eq 1 ]
}

# The lock connection, ssh [-o opt]... <host> bash -s. It reads the lock script
# through hold and answers LOCKED, unless what it is given first has it leave.
lock_connection() { # <shell run before the script is read> <shell run after LOCKED>
    mock_command_script ssh "
while [ \$# -gt 0 ]; do
    case \"\$1\" in -o) shift 2 ;; -*) shift ;; *) break ;; esac
done
shift
if [ \"\$*\" = 'bash -s' ]; then
    $1
    while IFS= read -r line; do [ \"\$line\" = hold ] && break; done
    echo LOCKED
    $2
fi
exec \"\$@\""
}

@test "a run over the load ceiling waits, then starts when the load falls" {
    export HELIX_TEST_MAX_LOAD=72 HELIX_TEST_LOAD_POLL_SECS=1
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    echo "103.20 90.00 80.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    # Each wait on the load drops it, so the second check passes.
    mock_command_script sleep "echo \"12.00 90.00 80.00 3/900 1234\" > \"$HELIX_TEST_LOADAVG_FILE\""
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
    contains "load 103, ceiling 72; waiting" "$output"
    [ -s "$MOCK_DOCKER_LOG" ]
}

@test "a run still over the ceiling after the wait limit refuses and never starts" {
    export HELIX_TEST_MAX_LOAD=72 HELIX_TEST_LOAD_WAIT_SECS=0
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    echo "72.00 90.00 80.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -ne 0 ]
    contains "still over its ceiling of 72" "$output"
    [ ! -s "$MOCK_DOCKER_LOG" ]
}

@test "a second run waits for the workdir lock and names the holder" {
    local lock ready out holder runner
    lock="$(lock_file)"
    ready="$BATS_TEST_TMPDIR/holder-ready"
    out="$BATS_TEST_TMPDIR/waiting.log"

    # A stand-in holder with a holder line in the format the script writes.
    holder=$(hold_flock "$lock" "$ready" 'held by pid %s: mutate 0123456 since 2026-09-24 12:00:00')
    wait_for_file "$ready"

    "$SCRIPT" --commit test >"$out" 2>&1 &
    runner=$!

    # The run names the holder from the lock file and stays blocked: every
    # line that follows the lock (job sizing onward) is still absent.
    wait_for_line "busy:" "$out"
    grep -q "busy: held by pid.*: mutate 0123456 since " "$out"
    refute_grep "available to helix-test" "$out"

    kill "$holder"
    wait "$holder" 2>/dev/null || true
    wait "$runner"
    grep -q "free; continuing" "$out"
}

@test "a job outlives a dropped link: the run reconnects and reports its output and exit status" {
    install_drop_ssh
    export MOCK_SSH_DROP_AFTER=job-start
    # HELIX_TEST_RECONNECT_SECS is left at its default: a default of 0 gives up
    # on the first drop.
    run "$SCRIPT" --commit exec -- MOCK-JOB
    [ "$status" -eq 3 ]
    [ "$(grep -c "lost the connection to testhost.invalid (ssh exit 255); the job keeps running there" <<<"$output")" -eq 1 ]
    [ "$(grep -c job-start <<<"$output")" -eq 1 ]
    contains "job-done" "$output"
    ! ls -d "$HELIX_TEST_LOCK_DIR"/*.job-* 2>/dev/null
}

# A waiting run whose link drops, and whose holder then lets go. The run's pid
# is left in RUNNER.
drop_during_lock_wait() { # <out file>
    local lock ready holder
    lock="$(lock_file)"
    ready="$BATS_TEST_TMPDIR/holder-ready"
    holder=$(hold_flock "$lock" "$ready" 'held by pid %s: mutate 0123456 since 2026-09-24 12:00:00')
    wait_for_file "$ready"
    timeout 40 "$SCRIPT" --commit test >"$1" 2>&1 3>&- &
    RUNNER=$!
    wait_for_line "busy:" "$1"
    touch "$MOCK_SSH_DROP"
    wait_for_line "lost the connection" "$1"
    kill "$holder"
    wait "$holder" 2>/dev/null || true
}

@test "a run waits out an orphaned container build before touching the tree" {
    # A build left running in the container by a run whose ssh side died
    # holds no lock; the next run must not reset the tree under it.
    export HELIX_TEST_ORPHAN_POLL_SECS=0
    export MOCK_PGREP_HITS="$BATS_TEST_TMPDIR/pgrep-hits"

    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "orphaned build still running in helix-test; waiting" "$output"
    # Two polls: the first sees the make, the second sees it gone.
    [ "$(cat "$MOCK_PGREP_HITS")" -eq 2 ]
    # The git sequence ran, and only after the wait cleared.
    grep -qF "git reset" "$MOCK_DOCKER_LOG"
}

@test "a tsan run that printed no Catch2 summary is not reported clean" {
    # The default docker stub runs nothing, so the log carries no summary.
    run "$SCRIPT" --commit tsan '[ams]'
    [ "$status" -eq 1 ]
    contains "not a clean TSAN result" "$output"
}

# A docker stub for the sanitizer cases: the job's make prints a Catch2 summary,
# and reading the job's report back (cat) answers with the report's own text.
fake_sanitizer_host() {
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    exec)
        case "$*" in
            *pgrep*) exit 1 ;;
            *" cat /tmp/"*) echo "WARNING: ThreadSanitizer: data race (pid=1)" ;;
            *test-tsan-one*) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"; echo "All tests passed (1 assertion in 1 test case)" ;;
            *) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG" ;;
        esac ;;
esac
exit 0'
}

@test "a sanitizer job writes its report to a file named for the job, and the run brings it home" {
    fake_sanitizer_host
    run "$SCRIPT" --commit tsan '[ams]'
    [ "$status" -eq 0 ]
    # make is told where to write: a file carrying this job's tag, never one
    # file shared by every job.
    grep -qE 'TSAN_REPORT_FILE=/tmp/tsan_output-helix-test-host-run\.job-[0-9A-Za-z.-]+\.[0-9]+\.txt' "$MOCK_DOCKER_LOG"
    refute_grep 'TSAN_REPORT_FILE=/tmp/tsan_output\.txt' "$MOCK_DOCKER_LOG"
    # The report sits beside the job's log and the run names it ...
    report=$(ls "$TMPDIR"/test-host-tsan-*.reports.txt)
    [ "$(cat "$report")" = "WARNING: ThreadSanitizer: data race (pid=1)" ]
    contains "→ sanitizer report: $report" "$output"
    # ... and the container's copy is dropped once it is read.
    grep -qE 'rm -f /tmp/tsan_output-helix-test-host-run\.job-[0-9A-Za-z.-]+\.[0-9]+\.txt' "$MOCK_DOCKER_LOG"
}

@test "test-tsan-one writes the report file it is given and reads its verdict from it" {
    # The real recipe and the real verdict macro, run on a stand-in binary.
    local mk="$WORKTREE_ROOT/mk/tests.mk" dir="$BATS_TEST_TMPDIR/recipe"
    local fake="$BATS_TEST_TMPDIR/fake-tsan" report="$BATS_TEST_TMPDIR/report.txt"
    mkdir -p "$dir"
    { printf 'SHELL := /bin/bash\nECHO := @echo\nQ := @\ntest-tsan-build: ;\n'
      sed -n '/^define report_sanitizer_result/,/^endef/p' "$mk"
      mk_fragment "$mk" '^# Run specific test with TSAN' test-tsan-one; } > "$dir/Makefile"
    grep -q '^test-tsan-one:' "$dir/Makefile" || fail "no test-tsan-one recipe in the fragment"
    cat > "$fake" <<'FAKE'
#!/bin/sh
echo "All tests passed (1 assertion in 1 test case)"
printf '%s\n' "$FAKE_REPORT_LINE"
FAKE
    chmod +x "$fake"

    # A clean binary: the run is its output in the file it was given.
    run make -C "$dir" --no-print-directory test-tsan-one TEST=x \
        TSAN_REPORT_FILE="$report" TEST_TSAN_BIN="$fake" TSAN_RUN_OPTIONS= SEED= \
        TSAN_REPORT_RE='WARNING: ThreadSanitizer' RED= BOLD= GREEN= RESET=
    [ "$status" -eq 0 ]
    contains "✓ TSAN clean — no sanitizer reports" "$output"
    [ "$(cat "$report")" = "All tests passed (1 assertion in 1 test case)" ]

    # A reporting binary: the verdict comes from that file.
    FAKE_REPORT_LINE="WARNING: ThreadSanitizer: data race" \
    run make -C "$dir" --no-print-directory test-tsan-one TEST=x \
        TSAN_REPORT_FILE="$report" TEST_TSAN_BIN="$fake" TSAN_RUN_OPTIONS= SEED= \
        TSAN_REPORT_RE='WARNING: ThreadSanitizer' RED= BOLD= GREEN= RESET=
    [ "$status" -ne 0 ]
    contains "✗ TSAN FAILED — 1 sanitizer report(s) in $report" "$output"
}

# The jobpool execs the job made, without the watchdog's consumer (sh).
job_pool_execs() {
    grep -vx "jobpool exec sh" "$MOCK_JOBPOOL_LOG"
}

# A jobpool on the test host whose state dir is $BATS_TEST_TMPDIR/mnt/.jobpool. It
# records exec and the command it runs, and container-env prints a marker naming
# the dir it was given.
fake_jobpool() {
    export HELIX_TEST_JOBPOOL="$BATS_TEST_TMPDIR/fake-jobpool"
    export MOCK_JOBPOOL_LOG="$BATS_TEST_TMPDIR/jobpool.log"
    cat > "$HELIX_TEST_JOBPOOL" <<'FAKE'
#!/bin/sh
case "$1" in
    ensure) echo "$BATS_TEST_TMPDIR/mnt/.jobpool/fifo" ;;
    container-env) echo "POOLENV:$2" ;;
    status) echo '{"running":true,"target":30,"available":30}' ;;
    exec) echo "jobpool exec $3" >> "$MOCK_JOBPOOL_LOG"; shift 2; exec "$@" ;;
    *) exit 2 ;;
esac
FAKE
    chmod +x "$HELIX_TEST_JOBPOOL"
}

# The container half run for real: docker exec of the job exports its -e
# variables and runs the bash -lc script here, against a make that prints what
# it was given. container-env opens a real FIFO, so its mode decides whether
# the job joins.
run_container_job() {
    export POOL_FIFO="$BATS_TEST_TMPDIR/pool-fifo"
    mkfifo -m 600 "$POOL_FIFO"
    cat > "$HELIX_TEST_JOBPOOL" <<'FAKE'
#!/bin/sh
case "$1" in
    ensure) echo "$BATS_TEST_TMPDIR/mnt/.jobpool/fifo" ;;
    container-env) echo "exec 3<>$POOL_FIFO 4<>$POOL_FIFO && export MAKEFLAGS=POOLED:$2" ;;
    status) echo '{"running":true,"target":30,"available":30}' ;;
    exec) echo "jobpool exec $3" >> "$MOCK_JOBPOOL_LOG"; shift 2; exec "$@" ;;
    *) exit 2 ;;
esac
FAKE
    mock_command_script make 'echo "MAKE: $* MAKEFLAGS=${MAKEFLAGS:-}"'
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    inspect) echo "$MOCK_MOUNTS" ;;
    exec)
        case "$*" in
            *pgrep*) exit 1 ;;
            *unit-sweep*)
                # A container starts from its own environment.
                unset MAKEFLAGS MFLAGS MAKELEVEL
                shift
                while [ "$1" != bash ]; do
                    [ "$1" = -e ] && export "$2"
                    shift
                done
                exec bash -c "$3" ;;
        esac ;;
esac
exit 0'
    export MOCK_MOUNTS="$BATS_TEST_TMPDIR/mnt /work"
}

@test "with jobpool on the test host the container joins it and make gets no -j" {
    fake_jobpool
    run_container_job
    run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    contains "joining jobpool: target 30" "$output"
    contains "MAKE: unit-sweep NPROCS=96 MAKEFLAGS=POOLED:/work/.jobpool" "$output"
    [ "$(job_pool_execs)" = "jobpool exec sudo" ]
}

# --- mutate yields to every other job ---------------------------------------

# docker exec runs the mutate job's bash -lc script here for real, against a
# python3 that prints the scheduling it inherited and the jobserver it was handed.
run_mutate_for_real() {
    mock_command_script make 'echo "MAKE: $*" >> "$BATS_TEST_TMPDIR/make.log"'
    # The host's scheduler daemon (system76-scheduler on Pop!_OS) can move a
    # shell back to SCHED_OTHER within seconds, so the tests read the chrt call
    # the job made rather than the policy the kernel holds afterwards.
    mock_command_script chrt 'echo "$*" >> "$BATS_TEST_TMPDIR/chrt.log"'
    mock_command_script python3 'echo "NICE: $(nice)"; echo "MAKEFLAGS=${MAKEFLAGS:-}"; echo "VERDICT: CLEAN"'
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    inspect) [ -n "${MOCK_MOUNTS:-}" ] && echo "$MOCK_MOUNTS" ;;
    exec)
        case "$*" in
            *pgrep*) exit 1 ;;
            *mutate_diff*)
                unset MAKEFLAGS MFLAGS MAKELEVEL
                shift
                while [ "$1" != bash ]; do
                    [ "$1" = -e ] && export "$2"
                    shift
                done
                exec bash -c "$3" ;;
            *) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG" ;;
        esac ;;
esac
exit 0'
}

@test "a mutate run that printed no verdict is not reported clean" {
    run_mutate_for_real
    mock_command_script python3 'exit 0'
    cd "$BATS_TEST_TMPDIR" || return 1
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 1 ]
    contains "no mutation verdict" "$output"
}

@test "mutate beside a jobpool runs outside it, at SCHED_IDLE and nice 19" {
    fake_jobpool
    export MOCK_MOUNTS="$BATS_TEST_TMPDIR/mnt /work"
    run_mutate_for_real
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    contains "background job: SCHED_IDLE, outside the jobpool" "$output"
    grep -qx -- "-i -p 0 [0-9]*" "$BATS_TEST_TMPDIR/chrt.log"
    contains "NICE: 19" "$output"
    printf '%s\n' "$output" | grep -qx 'MAKEFLAGS='
    lacks "could not lower" "$output"
    [ ! -e "$MOCK_JOBPOOL_LOG" ]
}

# --- gates outrank every other run ------------------------------------------

# --- ZFS: leftover cap marker, zfs_arc_sys_free check ----------------------

fake_zfs() { # <zfs_arc_max> <zfs_arc_sys_free>
    mkdir -p "$BATS_TEST_TMPDIR/zfs"
    export HELIX_TEST_ARC_PARAM="$BATS_TEST_TMPDIR/zfs/zfs_arc_max"
    export HELIX_TEST_ARC_SYS_FREE="$BATS_TEST_TMPDIR/zfs/zfs_arc_sys_free"
    echo "$1" > "$HELIX_TEST_ARC_PARAM"
    echo "$2" > "$HELIX_TEST_ARC_SYS_FREE"
}

SYS_FREE=$((64 * 1024 * 1024 * 1024))

# --- the watchdog, alone ----------------------------------------------------

# A job directory as hold() leaves it, its wrapper a sleep in a group of its own,
# and the watchdog's functions from the script, run with docker stubbed out.
watchdog_fixture() { # <heartbeat age in seconds>
    JOB="$BATS_TEST_TMPDIR/job"
    mkdir -p "$JOB"
    setsid sleep 300 < /dev/null > /dev/null 2>&1 &
    WRAPPER=$!
    echo "$WRAPPER" > "$JOB/pid"
    touch -d "-$1 seconds" "$JOB/heartbeat"
    FUNCS="$BATS_TEST_TMPDIR/watchdog.sh"
    snippets job_kill_snippet watchdog_snippet > "$FUNCS"
    bash -n "$FUNCS"
    grep -q "^helix_job_watchdog()" "$FUNCS"
}

@test "the watchdog stops a job no run has pinged for the client grace" {
    watchdog_fixture 100
    run timeout 20 bash -c '. "$1"; helix_job_watchdog "$2" helix-test tag-x /work/none 1 50 30 0.1' _ "$FUNCS" "$JOB"
    [ "$status" -eq 0 ]
    ! kill -0 "$WRAPPER" 2>/dev/null || { kill -9 "$WRAPPER"; false; }
    [ ! -e "$JOB" ]
    grep -qF "no run has followed it for" "$JOB.log"
}

@test "a finished job's last sweep spares the tree's next job and stops its own leftovers" {
    watchdog_fixture 0
    local tree="$BATS_TEST_TMPDIR/trees/tree-x" lock="$BATS_TEST_TMPDIR/tree-x.lock" holder next own
    mkdir -p "$tree"
    # The tree's next job: it holds the tree lock and runs in the tree, with a tag of its own.
    holder=$(hold_flock "$lock" "$BATS_TEST_TMPDIR/ready" 'held by pid %s: the next job')
    wait_for_file "$BATS_TEST_TMPDIR/ready"
    (cd "$tree" && exec env HELIX_TEST_JOB=tag-next sleep 300) < /dev/null > /dev/null 2>&1 &
    next=$!
    # This job's own leftover, outside the tree.
    env HELIX_TEST_JOB=tag-x sleep 300 < /dev/null > /dev/null 2>&1 &
    own=$!
    echo 0 > "$JOB/rc"
    run timeout 20 bash -c '. "$1"; helix_job_watchdog "$2" helix-test tag-x "$3" 1 50 30 0.1 "$4"' \
        _ "$FUNCS" "$JOB" "$tree" "$lock"
    local spared=0 stopped=1
    kill -0 "$next" 2>/dev/null && spared=1
    kill -0 "$own" 2>/dev/null && stopped=0
    kill "$next" "$own" "$WRAPPER" "$holder" 2>/dev/null || true
    [ "$status" -eq 0 ]
    [ "$spared" = 1 ]
    [ "$stopped" = 1 ]
}

# --- stopping a job keeps the pool's tokens ---------------------------------

# Tokens waiting in a FIFO, by FIONREAD, without taking any: how jobpool's
# status counts them.
fifo_tokens() { # <fifo>
    local req=0x541B
    [ "$(uname -s)" != Darwin ] || req=0x4004667f
    perl -MFcntl -e 'sysopen(my $f, $ARGV[0], O_RDWR|O_NONBLOCK) or exit 1; my $n = pack("i", 0); ioctl($f, hex($ARGV[1]), $n) or exit 1; print unpack("i", $n)' "$1" "$req"
}

# A job as the container runs it, joined to a pool of its own: bash opens the
# FIFO on 3 and 4 and exports MAKEFLAGS, make recurses once through $(MAKE),
# and the sub-make takes every token for its six jobs. Its children take two
# seconds to die on TERM, as a compiler under load does, so a second TERM
# reaching the sub-make while it waits for them finds it waiting.
pooled_job_fixture() { # <tokens>
    POOL="$BATS_TEST_TMPDIR/pool"
    mkdir -p "$POOL"
    mkfifo "$POOL/fifo"
    exec 9<>"$POOL/fifo"
    TOKENS=$1
    printf '%*s' "$TOKENS" '' | tr ' ' '+' >&9
    printf 'all:\n\t@$(MAKE) --no-print-directory -f sub.mk all\n' > "$POOL/top.mk"
    { echo 'JOBS := j1 j2 j3 j4 j5 j6'
      echo 'all: $(JOBS)'
      echo '$(JOBS):'
      echo "	@sh -c 'trap \"sleep 2; exit 143\" TERM; sleep 600 & wait'"; } > "$POOL/sub.mk"
    TAG="kill-pool-$$"
    FUNCS="$BATS_TEST_TMPDIR/kill.sh"
    snippets job_kill_snippet > "$FUNCS"
    bash -n "$FUNCS"
    grep -q "^helix_job_kill()" "$FUNCS"
    HELIX_TEST_JOB=$TAG bash -c 'if { exec 3<>"'"$POOL"'/fifo" 4<>"'"$POOL"'/fifo" && export MAKEFLAGS="-j --jobserver-auth=3,4" CARGO_MAKEFLAGS="-j --jobserver-auth=3,4"; } 2>/dev/null; then :; else exit 9; fi; cd "'"$POOL"'" && make -f top.mk all' > "$POOL/out.log" 2>&1 &
    WRAPPER=$!
    local _
    for _ in $(seq 1 200); do [ "$(fifo_tokens "$POOL/fifo")" = 0 ] && break; sleep 0.05; done
}

# A stop that failed leaves its tree sleeping: end it, by the pids its tag names.
teardown() {
    [ -n "${TAG:-}" ] || return 0
    local p
    for p in $(grep -lz "HELIX_TEST_JOB=$TAG" /proc/[0-9]*/environ 2>/dev/null | cut -d/ -f3); do kill -KILL "$p" 2>/dev/null; done
}

@test "a stop returns every pool token the job's make holds" {
    command -v perl >/dev/null 2>&1 || skip "counting a FIFO needs perl"
    make --version 2>/dev/null | head -n 1 | grep -Eq '^GNU Make (4\.[2-9]|[5-9])' || skip "joining a pool needs GNU make 4.2 or later"
    pooled_job_fixture 4
    [ "$(fifo_tokens "$POOL/fifo")" = 0 ] || { cat "$POOL/out.log"; fail "the make took no pool token"; }
    # Two stops overlapping, the second 0.3s in: the second TERM that reaches
    # the sub-make while it waits for its children. In the container the
    # parent make's own forward supplies that TERM microseconds after the
    # loop's, close enough to coalesce about half the time, so a lone stop is
    # a coin flip; a second instance is the same TERM, on demand.
    timeout 40 bash -c '. "$1"; helix_job_kill helix-test "$2" "" 3' _ "$FUNCS" "$TAG" & local first=$!
    sleep 0.3
    timeout 40 bash -c '. "$1"; helix_job_kill helix-test "$2" "" 3' _ "$FUNCS" "$TAG" & local second=$!
    wait "$first"; local rc1=$?
    wait "$second"; local rc2=$?
    wait "$WRAPPER" 2>/dev/null || true
    # Counted before 9 closes: the last descriptor on a FIFO takes what it holds with it.
    local got
    got=$(fifo_tokens "$POOL/fifo")
    exec 9>&-
    [ "$rc1$rc2" = 00 ]
    echo "tokens back after the stop: $got of $TOKENS"
    [ "$got" = "$TOKENS" ]
}
