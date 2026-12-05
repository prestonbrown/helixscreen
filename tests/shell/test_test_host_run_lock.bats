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

@test "on a Mac a run re-executes itself holding the machine awake" {
    mock_command_script uname 'echo Darwin'
    mock_command_script caffeinate 'echo "awake: $*"'
    unset HELIX_TEST_AWAKE
    run "$SCRIPT" --help
    [ "$status" -eq 0 ]
    contains "awake: -is $SCRIPT --help" "$output"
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

# The connection here dies the moment it locks, and whether bash reaps it before
# or after the lock script's write returns is a race the runner wins on a quiet
# machine. A stand-in for that write which lingers after it has the runner still
# waiting on the write with the connection reaped, on every run. The real cat by
# its path: a stand-in calling `cat` calls itself.
@test "a lock connection lost right after locking reports the failed start" {
    mock_command_script cat '/bin/cat "$@"; exec sleep "${MOCK_CAT_HOLD:-0}"'
    lock_connection '' 'exit 0'
    run env MOCK_CAT_HOLD=0.1 "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 255 ]
    contains "could not start the job" "$output"
    ! contains "unbound variable" "$output"
}

# The connection can also die with the job line on its way. A line longer than the
# pipe, as a long command to exec makes, blocks its writer until the reader is gone,
# and the byte written next then meets a closed pipe, which ends a writer by SIGPIPE
# without a word. This connection leaves as the line's first byte lands.
@test "a lock connection that dies as the job line is written reports the failed start" {
    lock_connection '' 'dd bs=1 count=1 2>/dev/null; exit 0'
    # Three hundred arguments of a thousand characters: one long one is too long for exec.
    run "$SCRIPT" --commit test $(head -c 300000 /dev/zero | tr '\0' x | fold -w 1000)
    [ "$status" -eq 255 ]
    contains "could not start the job" "$output"
}

# The connection can be gone before the lock script is written, as one to a host
# that refuses it can be: nothing reads the script then, and its write ended the
# runner by SIGPIPE, without a word.
@test "a lock connection gone before the lock script is written reports the failed lock" {
    lock_connection 'exit 255' ''
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 1 ]
    contains "could not take the" "$output"
}

# The connection can go at any moment after the lock is taken, with a sync or
# more still to run before the job is asked for. This one lives until the sync's
# first remote script runs, which is after the lock and before the job.
@test "a lock connection that dies between the lock and the job reports the failed start" {
    export MOCK_DIE_AT="$BATS_TEST_TMPDIR/sync-begun"
    # A tree to sync with nothing in it: this file's git stand-in lists no files.
    mkdir -p "$BATS_TEST_TMPDIR/tree-x"
    cp "$BATS_TEST_TMPDIR/bin/git" "$BATS_TEST_TMPDIR/git-of-setup"
    mock_command_script git 'case "$*" in ls-files*) exit 0 ;; esac; exec "$BATS_TEST_TMPDIR/git-of-setup" "$@"'
    mock_command_script ssh '
while [ $# -gt 0 ]; do
    case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac
done
shift
if [ "$*" = "bash -s" ]; then
    while IFS= read -r line; do [ "$line" = hold ] && break; done
    echo LOCKED
    while [ ! -e "$MOCK_DIE_AT" ]; do sleep 0.01; done
    exit 0
fi
[ "$1 $2" = "bash -se" ] && : > "$MOCK_DIE_AT"
# The sync reaches rsync as one command line for a shell, as under sshd.
exec bash -c "$*"'
    run "$SCRIPT" test "[tag]"
    [ "$status" -eq 255 ]
    contains "could not start the job on testhost.invalid" "$output"
    ! contains "unbound variable" "$output"
    [ -e "$MOCK_DIE_AT" ]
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

@test "a run under the load ceiling starts without waiting" {
    export HELIX_TEST_MAX_LOAD=72
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    echo "71.99 90.00 80.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
    lacks "waiting" "$output"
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

@test "with no ceiling set, a run waits under four fifths of the host's CPUs" {
    unset HELIX_TEST_MAX_LOAD
    export HELIX_TEST_LOAD_WAIT_SECS=0
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    mock_command_script nproc 'echo 72'
    echo "57.10 50.00 40.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -ne 0 ]
    contains "still over its ceiling of 57" "$output"
    [ ! -s "$MOCK_DOCKER_LOG" ]
    echo "56.90 50.00 40.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
    lacks "waiting" "$output"
}

@test "the default ceiling is never below 1, and the wait names its override" {
    unset HELIX_TEST_MAX_LOAD
    export HELIX_TEST_LOAD_WAIT_SECS=1 HELIX_TEST_LOAD_POLL_SECS=1
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    mock_command_script nproc 'echo 1'
    mock_command_script sleep ':'
    echo "1.00 1.00 1.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -ne 0 ]
    contains "ceiling 1; waiting for its one-minute load to fall under 1" "$output"
    contains "HELIX_TEST_MAX_LOAD=N sets the ceiling, 0 never waits" "$output"
}

@test "a ceiling of zero never waits, and an unreadable load does not block" {
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    echo "999.00 90.00 80.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    HELIX_TEST_MAX_LOAD=0 run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
    export HELIX_TEST_MAX_LOAD=72 HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/absent"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
}

@test "beside a running jobpool a run with no ceiling named does not wait for the load" {
    fake_jobpool
    unset HELIX_TEST_MAX_LOAD
    export HELIX_TEST_LOAD_WAIT_SECS=0
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    mock_command_script nproc 'echo 72'
    echo "999.00 90.00 80.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
    contains "jobpool running on testhost.invalid (target 30)" "$output"
    lacks "waiting" "$output"
    [ -s "$MOCK_DOCKER_LOG" ]
}

@test "a ceiling named by hand holds beside a running jobpool" {
    fake_jobpool
    export HELIX_TEST_MAX_LOAD=72 HELIX_TEST_LOAD_POLL_SECS=1
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    echo "103.20 90.00 80.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    mock_command_script sleep "echo \"12.00 90.00 80.00 3/900 1234\" > \"$HELIX_TEST_LOADAVG_FILE\""
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -eq 0 ]
    contains "load 103, ceiling 72; waiting" "$output"
    lacks "does not wait for the load" "$output"
}

@test "a jobpool whose daemon is not running leaves the load gate in place" {
    fake_jobpool
    # With no daemon, status prints nothing and exits 1.
    sed -i 's/^    status) .*/    status) exit 1 ;;/' "$HELIX_TEST_JOBPOOL"
    unset HELIX_TEST_MAX_LOAD
    export HELIX_TEST_LOAD_WAIT_SECS=0
    export HELIX_TEST_LOADAVG_FILE="$BATS_TEST_TMPDIR/loadavg"
    mock_command_script nproc 'echo 72'
    echo "57.10 50.00 40.00 3/900 1234" > "$HELIX_TEST_LOADAVG_FILE"
    run "$SCRIPT" --commit test "[tag]"
    [ "$status" -ne 0 ]
    contains "still over its ceiling of 57" "$output"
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

@test "a job a signal stopped says so, since the stopped process cannot" {
    run "$SCRIPT" --commit exec -- MOCK-SIGTERM
    [ "$status" -eq 143 ]
    contains "the job ended with status 143: something in it was stopped by signal 15" "$output"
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

@test "a link that drops while the run waits for the lock reconnects and takes the tree once" {
    local out="$BATS_TEST_TMPDIR/waiting.log"
    install_drop_ssh
    drop_during_lock_wait "$out"
    wait "$RUNNER"
    grep -qF "while waiting for the $HELIX_TEST_WORKDIR lock (ssh exit 255); reconnecting" "$out"
    [ "$(grep -c "git reset" "$MOCK_DOCKER_LOG")" -eq 1 ]
    lock_released
    ! ls -d "$HELIX_TEST_LOCK_DIR"/*.job-* 2>/dev/null
}

@test "an attempt that takes the lock after its link dropped gives it to the reconnected one" {
    # The far end of the dropped link keeps running and takes the lock while
    # this side waits to reconnect; its LOCKED goes nowhere.
    local out="$BATS_TEST_TMPDIR/waiting.log"
    install_drop_ssh
    export MOCK_SSH_DROP_KEEP=1 HELIX_TEST_RECONNECT_PAUSE_SECS=2
    drop_during_lock_wait "$out"
    wait "$RUNNER"
    [ "$(grep -c "git reset" "$MOCK_DOCKER_LOG")" -eq 1 ]
    lock_released
    kill $(cat "$BATS_TEST_TMPDIR/ssh-keepers") 2>/dev/null || true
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

@test "the orphan probe counts only live makes, never a zombie" {
    # An unreaped zombie make never exits, so a probe that matched it would
    # block every later run.
    export MOCK_PGREP_LOG="$BATS_TEST_TMPDIR/pgrep-log"

    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    grep -qF "pgrep -x -r R,S,D,T,t make" "$MOCK_PGREP_LOG"
}

@test "-j is sized from what the container says it may allocate" {
    export MOCK_CONTAINER_MEM_KB=$(( 6 * 1048576 ))
    run "$SCRIPT" --commit test '[x]'
    [ "$status" -eq 0 ]
    contains "6GB available to helix-test" "$output"
}

@test "the container's memory probe carries lib/mem_available.sh and runs under sh" {
    run "$SCRIPT" --commit test '[x]'
    [ "$status" -eq 0 ]
    b64=$(sed -n 's/.*echo \([A-Za-z0-9+\/=]*\) | base64 -d | sh.*/\1/p' "$MOCK_DOCKER_LOG" | head -1)
    [ -n "$b64" ] || fail "no probe in: $(cat "$MOCK_DOCKER_LOG")"
    mkdir -p "$BATS_TEST_TMPDIR/cg"
    printf '10737418240\n' > "$BATS_TEST_TMPDIR/cg/memory.max"
    printf 'anon 0\n' > "$BATS_TEST_TMPDIR/cg/memory.stat"
    printf 'MemAvailable: 167000000 kB\n' > "$BATS_TEST_TMPDIR/meminfo"
    run env HELIX_CGROUP_ROOT="$BATS_TEST_TMPDIR/cg" HELIX_MEMINFO="$BATS_TEST_TMPDIR/meminfo" \
        sh -c 'echo "$1" | base64 -d | sh' _ "$b64"
    [ "$output" = "10485760" ]
}

@test "every docker exec names the container and a command" {
    # The heredoc is unquoted, so a backtick or $( ) left unescaped in it runs
    # on the caller's machine before ssh starts.
    run "$SCRIPT" --commit mutate
    [ "$status" -eq 0 ]
    lacks "requires at least" "$output"
    [ -s "$MOCK_DOCKER_LOG" ]
    run grep -v ' helix-test bash -lc ' "$MOCK_DOCKER_LOG"
    [ "$status" -eq 1 ]
}

@test "safe.directory reaches every exec's git without a global config write" {
    # Concurrent runs share one container; a `git config --global` write from
    # each races on /root/.gitconfig.lock and fails one of them.
    run "$SCRIPT" --commit mutate
    [ "$status" -eq 0 ]
    lacks "git config" "$(cat "$MOCK_DOCKER_LOG")"
    # The ccache settings exec (ccache-shared-config.sh, carried base64) runs no git.
    grep -qF "base64 -d" "$MOCK_DOCKER_LOG"
    run sh -c 'grep -vF "base64 -d" "$1" | grep -vF -- "-e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0=* "' _ \
        "$MOCK_DOCKER_LOG"
    [ "$status" -eq 1 ]
}

@test "the checkout's local main is brought level with origin/main before the reset" {
    # mutate_diff.py's default base reads the local main; a stale one yields a
    # base that refuses the run.
    run "$SCRIPT" --commit mutate
    [ "$status" -eq 0 ]
    grep -qF "git update-ref refs/heads/main FETCH_HEAD" "$MOCK_DOCKER_LOG"
    local sync_line reset_line
    sync_line=$(grep -nF "git update-ref refs/heads/main" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    reset_line=$(grep -nF "git reset" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    [ "$sync_line" -lt "$reset_line" ]
}

@test "patches are reapplied after the checkout, before the job runs" {
    # A submodule already at its pin keeps an earlier job's patches; a commit
    # that edits a patch would otherwise fail the build's drift check.
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    local reset_line reapply_line
    reset_line=$(grep -nF "git reset" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    reapply_line=$(grep -nF "make reapply-patches" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    [ -n "$reapply_line" ]
    [ "$reset_line" -lt "$reapply_line" ]
}

@test "the applied patches are undone before the submodules move to the new pins" {
    # `git submodule update` refuses to overwrite a patched file the new pin
    # changes, which strands the checkout whenever the patch set differs.
    run "$SCRIPT" --commit mutate
    [ "$status" -eq 0 ]
    local first_reset hard_reset update
    first_reset=$(grep -nF "make reset-patches" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    hard_reset=$(grep -nF "git reset --hard" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    update=$(grep -nF "git submodule update" "$MOCK_DOCKER_LOG" | head -1 | cut -d: -f1)
    [ -n "$first_reset" ] && [ -n "$update" ]
    [ "$first_reset" -lt "$hard_reset" ]
    grep -F "git submodule update" "$MOCK_DOCKER_LOG" | grep -qF "make reset-patches >/dev/null && git submodule update"
}

@test "tsan with tags runs test-tsan-one with the tags as one TEST argument" {
    # Stub the Catch2 summary a real tagged run tees into the log.
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    exec)
        case "$*" in
            *pgrep*) exit 1 ;;
            *test-tsan-one*) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"; echo "All tests passed (1 assertion in 1 test case)" ;;
            *) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG" ;;
        esac ;;
esac
exit 0'
    run "$SCRIPT" --commit tsan '[ams],[spoolman]'
    [ "$status" -eq 0 ]
    grep -qF 'make test-tsan-one TEST="[ams],[spoolman]"' "$MOCK_DOCKER_LOG"
    refute_grep 'make test-tsan ' "$MOCK_DOCKER_LOG"
}

@test "tsan with no tag runs the sharded suite" {
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    exec)
        case "$*" in
            *pgrep*) exit 1 ;;
            *"make test-tsan "*) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"; echo "✓ TSAN clean — no sanitizer reports" ;;
            *) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG" ;;
        esac ;;
esac
exit 0'
    run "$SCRIPT" --commit tsan
    [ "$status" -eq 0 ]
    grep -qF 'make test-tsan $HELIX_JFLAG' "$MOCK_DOCKER_LOG"
    grep -qE 'HELIX_JFLAG=-j[0-9]+ ' "$MOCK_DOCKER_LOG"
    refute_grep 'test-tsan-one' "$MOCK_DOCKER_LOG"
}

@test "asan refuses a [#file] filter before anything reaches the host" {
    run "$SCRIPT" --commit asan '[#test_foo]'
    [ "$status" -eq 2 ]
    contains "asan cannot filter by '[#test_foo]'" "$output"
    [ ! -e "$MOCK_DOCKER_LOG" ] || fail "reached docker: $(cat "$MOCK_DOCKER_LOG")"
}

@test "tsan refuses a [#file] filter before anything reaches the host" {
    run "$SCRIPT" --commit tsan '[#test_foo]'
    [ "$status" -eq 2 ]
    contains "tsan cannot filter by '[#test_foo]'" "$output"
    [ ! -e "$MOCK_DOCKER_LOG" ] || fail "reached docker: $(cat "$MOCK_DOCKER_LOG")"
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
    # make is told where to write: a file carrying this job's tag, never the
    # one file every job used to share.
    grep -qE 'TSAN_REPORT_FILE=/tmp/tsan_output-helix-test-host-run\.job-[0-9A-Za-z.-]+\.[0-9]+\.txt' "$MOCK_DOCKER_LOG"
    refute_grep 'TSAN_REPORT_FILE=/tmp/tsan_output\.txt' "$MOCK_DOCKER_LOG"
    # The report sits beside the job's log and the run names it ...
    report=$(ls "$TMPDIR"/test-host-tsan-*.reports.txt)
    [ "$(cat "$report")" = "WARNING: ThreadSanitizer: data race (pid=1)" ]
    contains "→ sanitizer report: $report" "$output"
    # ... and the container's copy is dropped once it is read.
    grep -qE 'rm -f /tmp/tsan_output-helix-test-host-run\.job-[0-9A-Za-z.-]+\.[0-9]+\.txt' "$MOCK_DOCKER_LOG"
}

@test "two sanitizer runs name two report files, so neither reads the other's verdict" {
    run "$SCRIPT" --commit tsan '[ams]'
    first=$(grep -oE 'TSAN_REPORT_FILE=[^ ]+' "$MOCK_DOCKER_LOG" | head -1)
    : > "$MOCK_DOCKER_LOG"
    run "$SCRIPT" --commit tsan '[ams]'
    second=$(grep -oE 'TSAN_REPORT_FILE=[^ ]+' "$MOCK_DOCKER_LOG" | head -1)
    [ -n "$first" ]
    [ -n "$second" ]
    [ "$first" != "$second" ]
}

@test "an asan job names its report file for the job as the tsan job does" {
    run "$SCRIPT" --commit asan '[ams]'
    grep -qE 'ASAN_REPORT_FILE=/tmp/asan_output-helix-test-host-run\.job-[0-9A-Za-z.-]+\.[0-9]+\.txt' "$MOCK_DOCKER_LOG"
    refute_grep 'ASAN_REPORT_FILE=/tmp/asan_output\.txt' "$MOCK_DOCKER_LOG"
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

@test "without jobpool on the test host the job sizes -j from memory" {
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "using -j" "$output"
    grep -qE 'HELIX_JFLAG=-j[0-9]+ helix-test bash -lc (renice [^;]*; )?make test \$HELIX_JFLAG' "$MOCK_DOCKER_LOG"
}

@test "test hands its arguments to helix-tests, in a run with no mirror" {
    run "$SCRIPT" --commit test -# '[#test_x]'
    [ "$status" -eq 0 ]
    grep -qF './build/bin/helix-tests -# ' "$MOCK_DOCKER_LOG"
    grep -qF 'test_x' "$MOCK_DOCKER_LOG"
}

@test "a quote in an argument survives the jobpool branch's quoting" {
    fake_jobpool
    export MOCK_MOUNTS="$BATS_TEST_TMPDIR/mnt /work"
    run "$SCRIPT" --commit test "it's"
    [ "$status" -eq 0 ]
    [ "$(job_pool_execs)" = "jobpool exec sudo" ]
    grep -qF "helix-tests it\\'s" "$MOCK_DOCKER_LOG"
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

@test "a pooled job keeps a jobpool consumer for as long as its watchdog lives" {
    # The daemon refills a pool that has no live consumer; an orphaned make in
    # the container, which it cannot see, would take every refill.
    fake_jobpool
    run_container_job
    mock_command_script make 'echo "MAKE: $* MAKEFLAGS=${MAKEFLAGS:-}"; sleep 1'
    run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    [ "$(job_pool_execs)" = "jobpool exec sudo" ]
    grep -qx "jobpool exec sh" "$MOCK_JOBPOOL_LOG"
}

@test "a container uid that cannot open the FIFO runs with its own -j" {
    [ "$(id -u)" != 0 ] || skip "root opens a mode-000 FIFO anyway"
    fake_jobpool
    run_container_job
    chmod 000 "$POOL_FIFO"
    run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    contains "cannot open the jobpool FIFO; using -j" "$output"
    printf '%s\n' "$output" | grep -qE '^MAKE: unit-sweep NPROCS=96 -j[0-9]+ MAKEFLAGS=$'
}

@test "a pool whose state the container cannot see is not joined" {
    fake_jobpool
    export MOCK_MOUNTS="/elsewhere /data"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "is not mounted in helix-test; sizing -j from memory" "$output"
    contains "using -j" "$output"
    refute_grep "POOLENV" "$MOCK_DOCKER_LOG"
    [ ! -e "$MOCK_JOBPOOL_LOG" ]
}

@test "a jobpool that will not start is named, and the job sizes -j from memory" {
    fake_jobpool
    printf '#!/bin/sh\nexit 1\n' > "$HELIX_TEST_JOBPOOL"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "jobpool ensure failed" "$output"
    contains "using -j" "$output"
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

@test "mutate hands each argument through whole, spaces included" {
    run_mutate_for_real
    mock_command_script python3 'case "$*" in *import*) exit 0 ;; esac; printf "ARG<%s>\n" "$@"; echo "VERDICT: CLEAN"'
    cd "$BATS_TEST_TMPDIR" || return 1
    run "$SCRIPT" mutate --tests-for 'src/a b.cpp=[one case]'
    [ "$status" -eq 0 ]
    contains "ARG<src/a b.cpp=[one case]>" "$output"
}

@test "a mutate run that printed no verdict is not reported clean" {
    run_mutate_for_real
    mock_command_script python3 'exit 0'
    cd "$BATS_TEST_TMPDIR" || return 1
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 1 ]
    contains "no mutation verdict" "$output"
}

@test "mutate passes --workers only to a mutate_diff.py that takes it" {
    run_mutate_for_real
    mock_command_script python3 'case "$*" in *import*) exit 0 ;; esac; printf "ARG<%s>\n" "$@"; echo "VERDICT: CLEAN"'
    cd "$BATS_TEST_TMPDIR" || return 1
    mkdir -p scripts
    echo "ap.add_argument('--jobs')" > scripts/mutate_diff.py
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    lacks "ARG<--workers>" "$output"
    echo "ap.add_argument('--workers')" >> scripts/mutate_diff.py
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    contains "ARG<--workers>" "$output"
}

@test "mutate makes the checkout's venv when it cannot import pytest" {
    run_mutate_for_real
    # The job's script runs in this directory: one with no venv of its own.
    cd "$BATS_TEST_TMPDIR" || return 1
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    run cat "$BATS_TEST_TMPDIR/make.log"
    contains "MAKE: venv-setup" "$output"
}

@test "mutate leaves a checkout venv that imports pytest alone" {
    run_mutate_for_real
    cd "$BATS_TEST_TMPDIR" || return 1
    mkdir -p .venv/bin
    printf '#!/bin/sh\nexit 0\n' > .venv/bin/python3
    chmod +x .venv/bin/python3
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    [ ! -e "$BATS_TEST_TMPDIR/make.log" ] || fail "venv-setup ran: $(cat "$BATS_TEST_TMPDIR/make.log")"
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

@test "mutate beside a jobpool takes half the -j free memory allows" {
    fake_jobpool
    export MOCK_MOUNTS="$BATS_TEST_TMPDIR/mnt /work"
    run_mutate_for_real
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    full=$(printf '%s\n' "$output" | sed -n 's/.*half of the -j\([0-9]*\) free memory allows.*/\1/p')
    used=$(printf '%s\n' "$output" | sed -n 's/.*using -j\([0-9]*\)$/\1/p')
    [ -n "$full" ]
    [ -n "$used" ]
    [ "$used" -eq $((full / 2)) ]
}

@test "a refused chrt still leaves mutate at nice 19, and is named" {
    run_mutate_for_real
    mock_command_script chrt 'exit 1'
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    contains "NICE: 19" "$output"
    contains "could not lower this background job with: chrt;" "$output"
}

@test "mutate beside a jobpool skips the global lock that sizes unpooled runs" {
    fake_jobpool
    export MOCK_MOUNTS="$BATS_TEST_TMPDIR/mnt /work"
    run_mutate_for_real
    exec 9>>"$HELIX_TEST_LOCK_DIR/helix-test-host-run.global.lock"
    flock -n 9
    run timeout 30 "$SCRIPT" mutate --tests '[x]'
    exec 9>&-
    [ "$status" -eq 0 ]
    lacks "waiting for the run ahead" "$output"
    contains "SCHED_IDLE" "$output"
}

@test "mutate on a host without a jobpool still drops to SCHED_IDLE" {
    run_mutate_for_real
    run "$SCRIPT" mutate --tests '[x]'
    [ "$status" -eq 0 ]
    contains "using -j" "$output"
    grep -qx -- "-i -p 0 [0-9]*" "$BATS_TEST_TMPDIR/chrt.log"
    contains "NICE: 19" "$output"
}

@test "only mutate yields: a gate's sweep beside the same pool joins it at its own priority" {
    fake_jobpool
    export MOCK_MOUNTS="$BATS_TEST_TMPDIR/mnt /work"
    HELIX_TEST_GATE=1 run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    lacks "background job" "$output"
    [ "$(job_pool_execs)" = "jobpool exec sudo" ]
    refute_grep "chrt" "$MOCK_DOCKER_LOG"
}

# --- gates outrank every other run ------------------------------------------

@test "a run outside a gate steps down to nice 19 before its command starts" {
    fake_jobpool
    run_container_job
    mock_command_script make 'echo "MAKE: $* NICE: $(nice)"'
    run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    printf '%s\n' "$output" | grep -qE '^\[[0-9]{2}:[0-9]{2}:[0-9]{2}\] test-host: running at nice 19 \(non-gate run'
    printf '%s\n' "$output" | grep -qE '^MAKE: unit-sweep .* NICE: 19$'
}

@test "the step-down cases hold when the gate that runs this file exports its own mark" {
    [ -z "${HELIX_STEP_DOWN_NESTED:-}" ] || skip "the nested run itself"
    HELIX_STEP_DOWN_NESTED=1 HELIX_TEST_GATE=1 HELIX_TEST_GATE_PRIORITY=0 \
        run bats -f 'steps down to nice 19|keeps its priority' "$BATS_TEST_FILENAME"
    [ "$status" -eq 0 ] || { printf '%s\n' "$output"; return 1; }
    [ "$(printf '%s\n' "$output" | grep -c '^ok ')" -eq 2 ]
}

@test "a gate's run keeps its priority, and HELIX_TEST_GATE_PRIORITY=0 leaves every run at its own" {
    local own
    own=$(nice)
    [ "$own" -lt 19 ] || skip "this shell already runs at nice 19"
    fake_jobpool
    run_container_job
    mock_command_script make 'echo "MAKE: $* NICE: $(nice)"'
    HELIX_TEST_GATE=1 run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    lacks "running at nice 19" "$output"
    printf '%s\n' "$output" | grep -qE "^MAKE: unit-sweep .* NICE: $own\$"
    HELIX_TEST_GATE_PRIORITY=0 run "$SCRIPT" --commit sweep
    [ "$status" -eq 0 ]
    lacks "running at nice 19" "$output"
    printf '%s\n' "$output" | grep -qE "^MAKE: unit-sweep .* NICE: $own\$"
}

# --- ZFS: leftover cap marker, zfs_arc_sys_free check ----------------------

fake_zfs() { # <zfs_arc_max> <zfs_arc_sys_free>
    mkdir -p "$BATS_TEST_TMPDIR/zfs"
    export HELIX_TEST_ARC_PARAM="$BATS_TEST_TMPDIR/zfs/zfs_arc_max"
    export HELIX_TEST_ARC_SYS_FREE="$BATS_TEST_TMPDIR/zfs/zfs_arc_sys_free"
    echo "$1" > "$HELIX_TEST_ARC_PARAM"
    echo "$2" > "$HELIX_TEST_ARC_SYS_FREE"
}

SYS_FREE=$((64 * 1024 * 1024 * 1024))

@test "a run leaves zfs_arc_max alone" {
    fake_zfs 269272276992 "$SYS_FREE"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    [ "$(cat "$HELIX_TEST_ARC_PARAM")" = 269272276992 ]
    lacks "zfs_arc" "$output"
}

@test "a cap marker left by a dead run is restored to the bytes it recorded" {
    local dead
    true & dead=$!; wait "$dead"
    fake_zfs 68719476736 "$SYS_FREE"
    echo "$dead 123456789" > "$HELIX_TEST_ARC_MARK"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "restored zfs_arc_max to 123456789" "$output"
    [ "$(cat "$HELIX_TEST_ARC_PARAM")" = 123456789 ]
    [ ! -e "$HELIX_TEST_ARC_MARK" ]
}

@test "a cap marker whose run is still live is left to that run" {
    fake_zfs 68719476736 "$SYS_FREE"
    echo "$$ 123456789" > "$HELIX_TEST_ARC_MARK"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    [ "$(cat "$HELIX_TEST_ARC_PARAM")" = 68719476736 ]
    [ -e "$HELIX_TEST_ARC_MARK" ]
}

@test "a cap marker with no bytes to restore stays and is named" {
    local dead
    true & dead=$!; wait "$dead"
    fake_zfs 68719476736 "$SYS_FREE"
    echo "$dead 0" > "$HELIX_TEST_ARC_MARK"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "holds no bytes to restore" "$output"
    [ -e "$HELIX_TEST_ARC_MARK" ]
    [ "$(cat "$HELIX_TEST_ARC_PARAM")" = 68719476736 ]
}

@test "zfs_arc_sys_free under the floor is warned about" {
    fake_zfs 269272276992 0
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    contains "zfs_arc_sys_free is 0 bytes" "$output"
}

@test "zfs_arc_sys_free at 64 GiB, or no ZFS at all, is not warned about" {
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    lacks "zfs_arc_sys_free" "$output"
    fake_zfs 269272276992 "$SYS_FREE"
    run "$SCRIPT" --commit test
    [ "$status" -eq 0 ]
    lacks "zfs_arc_sys_free" "$output"
}

@test "--commit excludes a client that still runs zeus-run.sh against the same checkout" {
    # zeus-run.sh locks helix-zeus-run-<checkout>.lock; both reset the checkout.
    local lock="$HELIX_TEST_LOCK_DIR/helix-zeus-run-helixscreen.lock" out runner holder
    holder=$(hold_flock "$lock" "$BATS_TEST_TMPDIR/ready" 'held by pid %s: mutate abc1234 since 2026-10-08 12:00:00')
    wait_for_file "$BATS_TEST_TMPDIR/ready"
    out="$BATS_TEST_TMPDIR/waiting.log"
    "$SCRIPT" --commit test >"$out" 2>&1 &
    runner=$!
    wait_for_line "busy:" "$out"
    grep -q "mutate abc1234" "$out"
    kill "$holder"; wait "$holder" 2>/dev/null || true
    wait "$runner"
}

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

@test "the watchdog leaves a job alone while it is pinged, and exits with it" {
    watchdog_fixture 0
    bash -c '. "$1"; helix_job_watchdog "$2" helix-test tag-x /work/none 1 50 30 0.1' _ "$FUNCS" "$JOB" &
    local wd=$!
    sleep 1
    kill -0 "$WRAPPER"
    kill -0 "$wd"
    [ ! -e "$JOB/rc" ]
    echo 0 > "$JOB/rc"
    for _ in $(seq 1 60); do kill -0 "$wd" 2>/dev/null || break; sleep 0.05; done
    ! kill -0 "$wd" 2>/dev/null
    kill "$WRAPPER"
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

@test "while this job's own hold shell keeps the tree lock, the last sweep still stops leftovers in the tree" {
    watchdog_fixture 0
    local tree="$BATS_TEST_TMPDIR/trees/tree-x" lock="$BATS_TEST_TMPDIR/tree-x.lock" hold left copy
    mkdir -p "$tree" "$BATS_TEST_TMPDIR/trees/.tree-x.mutate-w1"
    # This job's hold shell, as take_lock leaves it: it holds the lock until
    # the run's client exits, and the lock's line names its own pid.
    bash -c 'exec 9>>"$1"; flock 9; : > "$1"; printf "held by pid %s: this job\n" "$$" >&9
             touch "$2"; exec sleep 300' _ "$lock" "$BATS_TEST_TMPDIR/ready" < /dev/null > /dev/null 2>&1 &
    hold=$!
    wait_for_file "$BATS_TEST_TMPDIR/ready"
    # Leftovers whose environment lost the job's tag: in the tree, and in a mutate copy.
    (cd "$tree" && exec env -u HELIX_TEST_JOB sleep 300) < /dev/null > /dev/null 2>&1 &
    left=$!
    (cd "$BATS_TEST_TMPDIR/trees/.tree-x.mutate-w1" && exec env -u HELIX_TEST_JOB sleep 300) < /dev/null > /dev/null 2>&1 &
    copy=$!
    echo 0 > "$JOB/rc"
    run timeout 20 bash -c '. "$1"; helix_job_watchdog "$2" helix-test tag-x "$3" 1 50 30 0.1 "$4" "$5"' \
        _ "$FUNCS" "$JOB" "$tree" "$lock" "$hold"
    local stopped=1
    kill -0 "$left" 2>/dev/null && stopped=0
    kill -0 "$copy" 2>/dev/null && stopped=0
    kill "$left" "$copy" "$WRAPPER" "$hold" 2>/dev/null || true
    [ "$status" -eq 0 ]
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
