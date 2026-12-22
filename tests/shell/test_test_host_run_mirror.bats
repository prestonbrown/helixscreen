#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# test-host-run.sh mirrors the working tree to the test host (scripts/test-host-run.sh).
#
# A plain run copies the tree as it is on disk - uncommitted edits and
# untracked files included, ignored files and build output excluded - into a
# per-tree mirror on the test host, and runs the job there. Each mirror has its own
# lock, so two trees run at once while two runs of one tree queue.
#
# ssh is stubbed so its command runs here: rsync's remote half, the lock
# holder and the job heredoc all execute against a sandbox directory that
# stands in for the test host's mirror root. docker is stubbed to record, so no build
# runs. git is real: each test builds a small repository to sync.

TEST_HOST_RUN="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/test-host-run.sh"

setup() {
    load helpers
    load test_host_run_drop
    # A land-gate running this file marks its own test-host runs as a gate's;
    # each case here decides that for itself.
    unset HELIX_TEST_GATE HELIX_TEST_GATE_PRIORITY
    export HELIX_TEST_HOST=testhost.invalid
    export HELIX_TEST_LOCK_DIR="$BATS_TEST_TMPDIR/locks"
    export HELIX_TEST_TREES_HOST="$BATS_TEST_TMPDIR/host-trees"
    export TMPDIR="$BATS_TEST_TMPDIR"
    export MOCK_DOCKER_LOG="$BATS_TEST_TMPDIR/docker.log"
    export HELIX_TEST_JOBPOOL="$BATS_TEST_TMPDIR/no-jobpool"
    export HELIX_TEST_ARC_PARAM="$BATS_TEST_TMPDIR/no-zfs/zfs_arc_max"
    export HELIX_TEST_ARC_SYS_FREE="$BATS_TEST_TMPDIR/no-zfs/zfs_arc_sys_free"
    export HELIX_TEST_ARC_MARK="$BATS_TEST_TMPDIR/arc-mark"
    export HELIX_TEST_TREES=/work/trees
    export HELIX_TEST_ORPHAN_POLL_SECS=0 HELIX_TEST_WATCHDOG_POLL_SECS=0.2
    mkdir -p "$HELIX_TEST_LOCK_DIR"
    REAL_RSYNC=$(command -v rsync)
    export REAL_RSYNC

    # ssh [-o opt]... <host> <command...>: run the command here through a
    # shell, the way sshd hands it to the remote login shell.
    mock_command_script ssh '
while [ $# -gt 0 ]; do
    case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac
done
shift
exec bash -c "$*"'
    mock_command_script sudo 'shift; exec "$@"'
    mock_command_script docker '
case "$1" in
    ps) echo helix-test ;;
    start) exit 0 ;;
    inspect) exit 0 ;;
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
                # MOCK_LIVE_MAKE_DIR: a make (an orphan) runs in that tree.
                if [ -n "${MOCK_LIVE_MAKE_DIR:-}" ]; then
                    case "$*" in *"$MOCK_LIVE_MAKE_DIR|"*) exit 0 ;; esac
                fi
                # MOCK_PGREP_HITS: the first poll sees a live make, and
                # records what the mirror held at that moment.
                if [ -n "${MOCK_PGREP_HITS:-}" ]; then
                    n=$(cat "$MOCK_PGREP_HITS" 2>/dev/null || echo 0)
                    n=$((n + 1)); echo "$n" > "$MOCK_PGREP_HITS"
                    if [ "$n" -eq 1 ]; then
                        cat "$MOCK_MIRROR_PROBE" > "$MOCK_PGREP_SAW" 2>/dev/null || echo absent > "$MOCK_PGREP_SAW"
                        if [ -n "${MOCK_MIRROR_STALE:-}" ] && [ -e "$MOCK_MIRROR_STALE" ]; then
                            echo stale-present >> "$MOCK_PGREP_SAW"
                        fi
                        exit 0
                    fi
                fi
                # MOCK_RUN_PROBE: run the probe script itself, here.
                if [ -n "${MOCK_RUN_PROBE:-}" ]; then
                    shift; while [ "$1" != bash ]; do shift; done
                    exec bash -c "$3"
                fi
                exit 1 ;;
            *"base64 -d"*)
                # MOCK_CCACHE_DIR: run the ccache settings command here, against
                # that cache; its last argument is the bash -c script.
                echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"
                if [ -n "${MOCK_CCACHE_DIR:-}" ]; then
                    for a in "$@"; do last=$a; done
                    CCACHE_DIR=$MOCK_CCACHE_DIR exec bash -c "$last"
                fi ;;
            *) echo "[docker-exec] $*" >> "$MOCK_DOCKER_LOG"
               # MOCK_EXEC_DIR: run the job command there, with make logged to
               # MOCK_EXEC_LOG instead of run; its last argument is the bash -c script.
               if [ -n "${MOCK_EXEC_DIR:-}" ]; then
                   for a in "$@"; do last=$a; done
                   # The job tag reaches the job, as docker exec -e passes it.
                   for a in "$@"; do case "$a" in HELIX_TEST_JOB=*) export "$a" ;; esac; done
                   cd "$MOCK_EXEC_DIR" || exit 1
                   exec bash -c "make() { echo \"make \$*\" >> \"\$MOCK_EXEC_LOG\"; for a; do printf \"make-arg[%s]\\n\" \"\$a\" >> \"\$MOCK_EXEC_LOG\"; done; }; $last"
               fi
               # MOCK_SWEEP_FAILS=<mirror>: the sweep fails and leaves a
               # failing shard log in that mirror, as the real one does.
               if [ -n "${MOCK_SWEEP_FAILS:-}" ]; then
                   mkdir -p "$MOCK_SWEEP_FAILS/build/shard-artifacts/helix-shards-T1"
                   echo "hung in: a teardown case" > "$MOCK_SWEEP_FAILS/build/shard-artifacts/helix-shards-T1/92.log"
                   exit 2
               fi
               case "$*" in *mutate_diff*) echo "VERDICT: CLEAN" ;; esac ;;
        esac ;;
    *) echo "unhandled docker call: $*" >&2; exit 1 ;;
esac
exit 0'
}

# A repository named <name> under the sandbox, with one committed file, an
# ignore rule for build/ and *.ignored, and a commit identity.
make_tree() { # <name>
    local t="$BATS_TEST_TMPDIR/$1"
    mkdir -p "$t"
    git -C "$t" init -q -b main
    git -C "$t" config user.email t@example.com
    git -C "$t" config user.name tester
    printf 'build/\n*.ignored\n' > "$t/.gitignore"
    echo one > "$t/tracked.txt"
    git -C "$t" add .gitignore tracked.txt
    git -C "$t" commit -qm base --no-verify
    echo "$t"
}

mirror_of() { echo "$HELIX_TEST_TREES_HOST/$1"; }

@test "an uncommitted edit and an untracked file reach the mirror; ignored files and build/ do not" {
    local t m
    t=$(make_tree tree-a)
    m=$(mirror_of tree-a)
    echo edited > "$t/tracked.txt"
    echo new > "$t/untracked.txt"
    echo secret > "$t/local.ignored"
    mkdir -p "$t/build"; echo obj > "$t/build/thing.o"

    cd "$t"
    run "$TEST_HOST_RUN" test '[x]'
    [ "$status" -eq 0 ]
    [ "$(cat "$m/tracked.txt")" = edited ]
    [ "$(cat "$m/untracked.txt")" = new ]
    [ ! -e "$m/local.ignored" ]
    [ ! -e "$m/build" ]
    # The job runs in the mirror, not in the shared commit checkout.
    grep -qF -- "-w /work/trees/tree-a " "$MOCK_DOCKER_LOG"
    refute_grep "git reset" "$MOCK_DOCKER_LOG"
}

@test "a file deleted locally is gone from the mirror after the next sync" {
    local t m
    t=$(make_tree tree-a)
    m=$(mirror_of tree-a)
    echo a > "$t/committed-delete.txt"
    echo b > "$t/worktree-delete.txt"
    echo c > "$t/untracked-delete.txt"
    git -C "$t" add committed-delete.txt worktree-delete.txt
    git -C "$t" commit -qm more --no-verify
    cd "$t"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    [ -e "$m/committed-delete.txt" ] && [ -e "$m/worktree-delete.txt" ] && [ -e "$m/untracked-delete.txt" ]
    # Build output the job wrote is the mirror's own, never in the file list.
    mkdir -p "$m/build"; echo obj > "$m/build/keep.o"

    git -C "$t" rm -q committed-delete.txt
    git -C "$t" commit -qm drop --no-verify
    rm "$t/worktree-delete.txt" "$t/untracked-delete.txt"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    [ ! -e "$m/committed-delete.txt" ]
    [ ! -e "$m/worktree-delete.txt" ]
    [ ! -e "$m/untracked-delete.txt" ]
    [ -e "$m/tracked.txt" ]
    [ -e "$m/build/keep.o" ]
}

# A submodule at lib/<name> whose checkout lives elsewhere, reached through a
# symlink the way setup-worktree.sh shares lib/ with the main tree.
add_symlinked_submodule() { # <tree> <name> [private]
    local t="$1" name="$2" src="$BATS_TEST_TMPDIR/src-$2"
    git init -q -b main "$src"
    echo "$name source" > "$src/source.c"
    git -C "$src" add source.c
    git -C "$src" -c user.email=t@example.com -c user.name=t commit -qm sub --no-verify
    git -C "$t" -c protocol.file.allow=always submodule add -q "$src" "lib/$name"
    git -C "$t" commit -qm "add $name" --no-verify
    # A private checkout, as setup-worktree.sh gives lvgl, libhv, lua and helix-xml.
    [ "${3:-}" != private ] || return 0
    rm -rf "${t:?}/lib/$name"
    git clone -q "$src" "$BATS_TEST_TMPDIR/shared-$name"
    ln -s "$BATS_TEST_TMPDIR/shared-$name" "$t/lib/$name"
}

@test "a symlinked lib/ submodule syncs as the target's files, not a link" {
    local t m
    t=$(make_tree tree-a)
    m=$(mirror_of tree-a)
    add_symlinked_submodule "$t" lvgl
    add_symlinked_submodule "$t" wpa_supplicant
    # A patch-created file in a patched submodule is part of the source; build
    # output in a shared one belongs to the local toolchain.
    echo created > "$BATS_TEST_TMPDIR/shared-lvgl/patch-created.h"
    echo arm > "$BATS_TEST_TMPDIR/shared-wpa_supplicant/libwpa_client.a"
    cd "$t"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    [ -d "$m/lib/lvgl" ] && [ ! -L "$m/lib/lvgl" ]
    [ "$(cat "$m/lib/lvgl/source.c")" = "lvgl source" ]
    [ "$(cat "$m/lib/lvgl/patch-created.h")" = created ]
    [ -f "$m/lib/wpa_supplicant/source.c" ]
    [ ! -e "$m/lib/wpa_supplicant/libwpa_client.a" ]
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

hold_lock() { # <lock file> <ready marker>: prints the holder pid
    hold_flock "$1" "$2" 'held by pid %s: sweep 0123456 since 2026-10-08 12:00:00'
}

@test "two trees hold different locks and both proceed; two runs of one tree queue" {
    local a b holder out runner
    a=$(make_tree tree-a)
    b=$(make_tree tree-b)
    holder=$(hold_lock "$HELIX_TEST_LOCK_DIR/helix-test-host-run.tree-tree-a.lock" "$BATS_TEST_TMPDIR/ready")
    wait_for_file "$BATS_TEST_TMPDIR/ready"

    # tree-a's lock is held: tree-b runs straight through.
    cd "$b"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    lacks "busy:" "$output"
    grep -q "held by pid [0-9]*: test " "$HELIX_TEST_LOCK_DIR/helix-test-host-run.tree-tree-b.lock"

    # A run of tree-a waits for it, names the holder, and has synced nothing.
    out="$BATS_TEST_TMPDIR/waiting.log"
    cd "$a"
    "$TEST_HOST_RUN" test >"$out" 2>&1 &
    runner=$!
    wait_for_line "busy:" "$out"
    grep -q "busy: held by pid.*: sweep 0123456 since " "$out"
    [ ! -e "$(mirror_of tree-a)/tracked.txt" ]

    kill "$holder"
    wait "$holder" 2>/dev/null || true
    wait "$runner"
    grep -q "free; continuing" "$out"
    [ -e "$(mirror_of tree-a)/tracked.txt" ]
}

@test "--commit on an unpushed commit still refuses" {
    local t
    t=$(make_tree tree-a)
    cd "$t"
    run "$TEST_HOST_RUN" --commit test
    [ "$status" -eq 1 ]
    contains "is not on any remote branch" "$output"
    [ ! -e "$MOCK_DOCKER_LOG" ]
    [ ! -e "$(mirror_of tree-a)" ]
}

make_mirror() { # <name> <age in days>
    mkdir -p "$HELIX_TEST_TREES_HOST/$1"
    touch -d "$2 days ago" "$HELIX_TEST_TREES_HOST/$1/.helix-mirror-files"
}

# --- --probe: the automatic full-test-run default ---------------------------

# --- the orphan wait, and what may happen before it --------------------------

@test "mirror mode waits out an orphaned build before syncing or deleting anything" {
    # A run interrupted by Ctrl-C releases its lock while its make keeps
    # building in the mirror; the next run must not change files under it.
    local t m
    t=$(make_tree tree-a)
    m=$(mirror_of tree-a)
    echo doomed > "$t/doomed.txt"
    cd "$t"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    echo second-sync > tracked.txt
    rm doomed.txt
    export MOCK_PGREP_HITS="$BATS_TEST_TMPDIR/hits" MOCK_PGREP_SAW="$BATS_TEST_TMPDIR/saw"
    export MOCK_MIRROR_PROBE="$m/tracked.txt" MOCK_MIRROR_STALE="$m/doomed.txt"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    contains "orphaned build still running" "$output"
    # At the first poll the mirror still held the previous sync: neither the
    # new content nor the stale-file delete had happened yet.
    [ "$(cat "$MOCK_PGREP_SAW")" = "$(printf 'one\nstale-present')" ]
    [ "$(cat "$m/tracked.txt")" = second-sync ]
    [ ! -e "$m/doomed.txt" ]
}

@test "rsync's vanished-files exit is a sync, any other failure is not" {
    local t
    t=$(make_tree tree-a)
    # The local rsync only: the server half runs with --server.
    mock_command_script rsync '
"$REAL_RSYNC" "$@" || exit $?
case " $* " in *" --server "*|*" --dry-run "*) exit 0 ;; esac
case " $* " in *" --files-from="*) exit "${MOCK_RSYNC_RC:-0}" ;; esac'
    cd "$t"
    MOCK_RSYNC_RC=24 run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    MOCK_RSYNC_RC=23 run "$TEST_HOST_RUN" test
    [ "$status" -ne 0 ]
}

@test "a tree or --drop name that is not a plain name is refused" {
    mkdir -p "$HELIX_TEST_TREES_HOST/keep"
    local bad
    for bad in '*' '..' '.' 'a b' 'x$(touch pwned)' 'a/b'; do
        run "$TEST_HOST_RUN" --drop "$bad"
        [ "$status" -eq 2 ]
    done
    [ -d "$HELIX_TEST_TREES_HOST/keep" ]
    [ ! -e pwned ] && [ ! -e "$HELIX_TEST_TREES_HOST/pwned" ]
    local t
    t=$(make_tree 'tree$x')
    cd "$t"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 2 ]
    [ ! -e "$MOCK_DOCKER_LOG" ]
}

# --- content-compared sync, seeding a new mirror, per-tree mutate checkouts ---

mtime_of() { stat -c %Y "$1"; }

# Gives a mirror a build that counts as warm: a linked helix-tests and a
# dependency file naming the mirror's own container path, both an hour old.
warm_build() { # <tree name>
    local m="$HELIX_TEST_TREES_HOST/$1"
    mkdir -p "$m/build/bin" "$m/build/obj"
    echo bin > "$m/build/bin/helix-tests"
    printf '/work/trees/%s/build/obj/x.o: src/x.c /work/trees/%s-1.0/keep.h \\\n /work/trees/%s/include/y.h\n# root /work/trees/%s' "$1" "$1" "$1" "$1" > "$m/build/obj/x.d"
    printf "{'d':'/work/trees/%s','i':\"-I/work/trees/%s:x\"}\n" "$1" "$1" > "$m/build/obj/x.ccj"
    touch -d '1 hour ago' "$m/build/bin/helix-tests" "$m/build/obj/x.d"
}

@test "the sync compares content: a new local time alone rewrites nothing, a change with an old time is rewritten" {
    local t m before
    t=$(make_tree tree-a)
    m=$(mirror_of tree-a)
    cd "$t"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    touch -d '2 hours ago' "$m/tracked.txt"
    before=$(mtime_of "$m/tracked.txt")

    touch "$t/tracked.txt"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    [ "$(mtime_of "$m/tracked.txt")" -eq "$before" ]

    # An edit whose local time is older than any object the mirror built.
    echo changed > "$t/tracked.txt"
    touch -d '2001-01-01' "$t/tracked.txt"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    [ "$(cat "$m/tracked.txt")" = changed ]
    [ "$(mtime_of "$m/tracked.txt")" -gt "$before" ]
}

@test "a new tree's mirror is seeded from the nearest warm mirror, and the sync makes its files exact" {
    local a b c ma mb
    a=$(make_tree tree-a)
    echo gone > "$a/only-in-a.txt"
    echo same > "$a/same.txt"
    # A directory tree only a holds, under a directory b keeps a file in.
    mkdir -p "$a/assets/images/units/snapmaker_u1/4"
    echo art > "$a/assets/images/units/snapmaker_u1/4/a.png"
    git -C "$a" add only-in-a.txt same.txt assets
    git -C "$a" commit -qm a --no-verify
    # tree-c: three commits away from a's fork point; tree-b: one commit past a.
    git -C "$a" worktree add -q -b c "$BATS_TEST_TMPDIR/tree-c" HEAD~1
    c=$BATS_TEST_TMPDIR/tree-c
    for i in 1 2 3; do echo "$i" > "$c/c$i.txt"; git -C "$c" add "c$i.txt"; git -C "$c" commit -qm "c$i" --no-verify; done
    git -C "$a" worktree add -q -b b "$BATS_TEST_TMPDIR/tree-b"
    b=$BATS_TEST_TMPDIR/tree-b
    git -C "$b" rm -q only-in-a.txt
    git -C "$b" rm -rq assets/images/units
    echo b-edit > "$b/tracked.txt"
    mkdir -p "$b/assets/images"
    echo kept > "$b/assets/images/keep.txt"
    git -C "$b" add assets
    git -C "$b" commit -qam b --no-verify

    (cd "$a" && "$TEST_HOST_RUN" test >/dev/null)
    (cd "$c" && "$TEST_HOST_RUN" test >/dev/null)
    warm_build tree-a
    warm_build tree-c
    ma=$(mirror_of tree-a); mb=$(mirror_of tree-b)
    touch -d '3 hours ago' "$ma/same.txt" "$ma/tracked.txt"
    # The far mirror ran last: history decides, not recency.
    touch -d '2 days ago' "$ma/.helix-mirror-files"

    cd "$b"
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    contains "seeded tree-b's mirror from tree-a" "$output"
    [ -e "$mb/build/bin/helix-tests" ]
    # The seed's dependency file names this mirror's path; a sibling's path that
    # merely starts the same way is left alone, and its time is kept.
    [ "$(cat "$mb/build/obj/x.d")" = "$(printf '%s\n' '/work/trees/tree-b/build/obj/x.o: src/x.c /work/trees/tree-a-1.0/keep.h \' ' /work/trees/tree-b/include/y.h' '# root /work/trees/tree-b')" ]
    [ "$(stat -c %.9Y "$mb/build/obj/x.d")" = "$(stat -c %.9Y "$ma/build/obj/x.d")" ]
    [ "$(cat "$mb/build/obj/x.ccj")" = "{'d':'/work/trees/tree-b','i':\"-I/work/trees/tree-b:x\"}" ]
    # The files are exact: b's edit, a's extra file gone, an unchanged file
    # keeps the seed's time while a changed one is newer than the seed's build.
    [ "$(cat "$mb/tracked.txt")" = b-edit ]
    [ ! -e "$mb/only-in-a.txt" ]
    # A directory the seed held is gone once nothing of this tree's is left in
    # it, and so is the one above it, up to the first that still holds a file.
    [ ! -e "$mb/assets/images/units/snapmaker_u1/4/a.png" ]
    [ ! -e "$mb/assets/images/units/snapmaker_u1/4" ]
    [ ! -e "$mb/assets/images/units" ]
    [ "$(cat "$mb/assets/images/keep.txt")" = kept ]
    [ ! -e "$mb/.helix-mirror-files.stale" ]
    [ "$(mtime_of "$mb/same.txt")" -eq "$(mtime_of "$ma/same.txt")" ]
    [ "$(mtime_of "$mb/tracked.txt")" -gt "$(mtime_of "$mb/build/bin/helix-tests")" ]
    [ "$(cat "$mb/.helix-mirror-head")" = "$(git -C "$b" rev-parse HEAD)" ]
    # The seed itself is untouched, and nothing temporary is left behind.
    [ "$(cat "$ma/build/obj/x.d")" = "$(printf '%s\n' '/work/trees/tree-a/build/obj/x.o: src/x.c /work/trees/tree-a-1.0/keep.h \' ' /work/trees/tree-a/include/y.h' '# root /work/trees/tree-a')" ]
    [ ! -e "$mb+seeding" ]

    # A mirror that has a build/ is never seeded again, nor looks for a seed.
    run "$TEST_HOST_RUN" test
    [ "$status" -eq 0 ]
    lacks "seed" "$output"
}

# A pushed tree for mutate: the remote-tracking ref is what the push check reads.
pushed_tree() { # <name>
    local t
    t=$(make_tree "$1")
    git -C "$t" update-ref refs/remotes/origin/main HEAD
    echo "$t"
}

# The shared --commit checkout, as the host sees it: beside the mirror root.
shared_checkout() {
    local s="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$s/.git" "$s/build/obj"
    touch "$s/.git/index"
    printf '/work/helixscreen/build/obj/x.o: src/x.c\n' > "$s/build/obj/x.d"
    echo "$s"
}

@test "mutate on an unpushed commit still refuses, before any checkout is made" {
    local t
    t=$(make_tree tree-a)
    shared_checkout >/dev/null
    cd "$t"
    run "$TEST_HOST_RUN" mutate
    [ "$status" -ne 0 ]
    contains "push it first" "$output"
    [ ! -e "$BATS_TEST_TMPDIR/mutate/tree-a" ]
}

# --- test and exec: arguments arrive word for word -----------------------------

# A mirror run whose job command runs here, in a directory holding a stand-in
# helix-tests that logs each argument it receives on its own line.
job_runner() {
    export MOCK_EXEC_DIR="$BATS_TEST_TMPDIR/container" MOCK_EXEC_LOG="$BATS_TEST_TMPDIR/exec.log"
    mkdir -p "$MOCK_EXEC_DIR/build/bin"
    cat > "$MOCK_EXEC_DIR/build/bin/helix-tests" <<'EOF2'
#!/usr/bin/env bash
echo "helix-tests argc=$#" >> "$MOCK_EXEC_LOG"
for a in "$@"; do printf 'arg[%s]\n' "$a" >> "$MOCK_EXEC_LOG"; done
EOF2
    chmod +x "$MOCK_EXEC_DIR/build/bin/helix-tests"
    : > "$MOCK_EXEC_LOG"
    cd "$(make_tree tree-args)" || return 1
}

no_job_left() {
    ! ls -d "$HELIX_TEST_LOCK_DIR"/*.job-*/ 2>/dev/null
}

@test "a connection that drops during a silent job reconnects and still reports its output and exit status" {
    job_runner
    install_drop_ssh
    run "$TEST_HOST_RUN" exec -- bash -c 'echo before-drop; sleep 1; touch "$MOCK_SSH_DROP"; sleep 1; echo done-marker; exit 3'
    [ "$status" -eq 3 ]
    contains "lost the connection" "$output"
    contains "done-marker" "$output"
    # The resumed follow starts where the dropped one stopped: nothing twice.
    [ "$(cat "$TMPDIR"/test-host-exec-*.log | grep -c before-drop)" -eq 1 ]
    [ "$(cat "$TMPDIR"/test-host-exec-*.log | grep -c done-marker)" -eq 1 ]
    no_job_left
}

# A process the job started in a session of its own: no kill of the wrapper's
# process group reaches it, as none reaches a process in the container. Its pid
# is left in ORPHAN once it is running; the job itself then waits in sleep 60.
orphan_job() { # <runner output file>
    export ORPHANF="$BATS_TEST_TMPDIR/orphan.pid"
    "$TEST_HOST_RUN" exec -- bash -c 'setsid sleep 300 < /dev/null > /dev/null 2>&1 & echo $! > "$ORPHANF"; exec sleep 60' \
        > "$1" 2>&1 &
    RUNNER=$!
    for _ in $(seq 1 200); do [ -s "$ORPHANF" ] && break; sleep 0.05; done
    [ -s "$ORPHANF" ] || { cat "$1" >&3; return 1; }
    ORPHAN=$(cat "$ORPHANF")
    kill -0 "$ORPHAN"
}

gone_within() { # <pid> <seconds>
    local _
    for _ in $(seq 1 $(( $2 * 20 ))); do kill -0 "$1" 2>/dev/null || return 0; sleep 0.05; done
    kill -9 "$1" 2>/dev/null
    return 1
}

@test "a signal here stops the job's processes in the container, not just the wrapper's group" {
    job_runner
    local rc=0
    orphan_job "$BATS_TEST_TMPDIR/run.out"
    kill -TERM "$RUNNER"
    wait "$RUNNER" || rc=$?
    [ "$rc" -eq 143 ]
    # Gone before the run returned, not some time later.
    ! kill -0 "$ORPHAN" 2>/dev/null || { kill -9 "$ORPHAN"; false; }
    grep -qE "stopped [0-9]+ process\(es\)" "$BATS_TEST_TMPDIR/run.out"
    no_job_left
}

@test "a job whose wrapper dies without a status fails with its own exit code" {
    job_runner
    run "$TEST_HOST_RUN" exec -- bash -c 'kill -9 "$(cat "$HELIX_TEST_LOCK_DIR"/*.job-*/pid)"; sleep 3'
    [ "$status" -eq 254 ]
    contains "died without an exit status" "$output"
    no_job_left
}

