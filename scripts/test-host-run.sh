#!/usr/bin/env bash
# Run the expensive, non-interactive gates on a test host instead of the box you
# are typing on: any Linux machine with Docker, set up once by
# scripts/test-host-setup.sh and named in the build-hosts file (below).
#
#   scripts/test-host-run.sh mutate --tests '[1543]'     # the mutation gate
#   scripts/test-host-run.sh asan '[1543]'               # AddressSanitizer, one tag
#   scripts/test-host-run.sh asan                        # AddressSanitizer, full suite, sharded as CI runs it
#   scripts/test-host-run.sh tsan '[ams],[spoolman]'     # ThreadSanitizer, tags as ONE argument
#   scripts/test-host-run.sh tsan                        # ThreadSanitizer, full suite, sharded
#   scripts/test-host-run.sh test '[netd]'               # plain suite, one tag
#   scripts/test-host-run.sh test -# '[#test_foo]'        # every argument reaches helix-tests
#   scripts/test-host-run.sh exec -- bash ./x.sh          # any command in the synced mirror
#   scripts/test-host-run.sh exec --build -- ./build/bin/helix-tests --list-tags  # after make test
#   scripts/test-host-run.sh sweep                       # make unit-sweep, sharded
#   scripts/test-host-run.sh gate-unit GATE_CI_NPROCS=8   # land-gate's C++ lane: make gate-unit
#   scripts/test-host-run.sh asan-app help-qr --repeat 50  # the APP under ASAN
#   scripts/test-host-run.sh tsan-app help-qr --repeat 50  # the APP under TSan
#   scripts/test-host-run.sh plugin-host --layouts plain   # HelixPrint plugin matrix
#   scripts/test-host-run.sh runtime-cost     # what the built app costs (runtime_cost.py)
#
# plugin-host runs scripts/plugin-host-matrix.sh on the test host itself, not
# in the test container: it builds and starts a container per Moonraker
# vintage and printer layout, so it needs the host's docker. Its results come
# back to build/plugin-host/<timestamp>/. It is a mirror run only (no --commit).
#
# runtime-cost measures the app the mirror's last `exec -- make` linked, in a
# container of its own from the test image: counting instructions needs
# CAP_PERFMON, which the shared container does not have. Mirror run only.
#
# test and exec hand their arguments over word for word: each one is quoted
# here (printf %q) and arrives in the container as one argument, so a space,
# a quote or a semicolon in it is data, never shell.
#
# An INT, TERM or HUP to this script stops its job on the test host, and the
# script exits only once nothing of the job is left running in the container:
# every process of a job carries HELIX_TEST_JOB=<its id> in its environment,
# and the stop sends each one TERM, then KILL after HELIX_TEST_KILL_GRACE_SECS
# (15). A make gets its TERM only once nothing of the job is its child any
# more: a second TERM kills make before it returns its pool tokens
# (job_kill_snippet). docker exec never stops what it started when its own
# client dies, so killing the ssh, the docker client or the host-side wrapper
# alone leaves the build running in the container. A pooled build that
# outlives its wrapper is also invisible to jobpool, whose leak repair then
# refills the pool every few seconds while the orphan keeps taking tokens, so
# it runs many times the pool's size at once.
#
# A run killed outright (SIGKILL) cannot stop its job, so a watchdog on the test
# host does: the run pings its job's log follow every few seconds, and when the
# pings stop the watchdog stops the job, HELIX_TEST_CLIENT_GONE_SECS (30) after
# the run's end of the connection closes, or HELIX_TEST_CLIENT_GRACE_SECS
# (RECONNECT_SECS + 60) after the last ping when the link went silent instead.
# The watchdog is the job's jobpool consumer as well, so the pool counts the
# job as holding tokens for as long as any process of it lives.
#
# A shell without job control (any `zsh -c` or `bash -c`, a script, an agent's tool
# call; bash and zsh alike) starts a `&` job with SIGINT ignored, and bash
# cannot trap a signal it was started ignoring, so INT does nothing to such a
# run; send TERM. In an interactive shell a background job is outside the
# terminal's foreground group, so Ctrl-C never reaches it: `fg` it first.
#
# The app modes are here for the same reason asan is: the run is long and
# non-interactive, and the container's image (SDL, no ld.so.preload) is the
# only place an instrumented desktop app runs cleanly.
#
# A whole-suite C++ verdict comes from sweep, which shards the way CI and the
# local gate do. test with no tag runs the suite in one process, where
# cross-test contamination fails cases no branch touched, so it is not a gate.
# bats is not run here, and exec refuses it: the container is root (a
# read-only directory is writable), its mirror has no .git, and it has no GNU
# parallel or shellcheck, so the shell suite fails on its environment. Run
# `make test-shell` locally, or on helix-dev (docker/Dockerfile.dev), which is
# built for it.
#
# Why these two in particular:
#
#   mutate  mutate_diff.py rebuilds and re-runs the suite once per changed hunk,
#           so it is the most expensive and least interactive thing in the loop.
#
#   asan    a desktop whose /etc/ld.so.preload holds a library (libinput-config,
#           say) loads ASAN's runtime second, so the binary produces NO test
#           output and exits 0 - a pass that ran nothing. The container has no
#           /etc/ld.so.preload, so ASAN works there with no workaround, and its
#           image matches CI's, which is why sanitizer findings reproduce.
#
# What runs is the working tree as it is on disk: uncommitted edits and
# untracked files included, ignored files excluded. It is copied to a mirror on
# the test host, one per tree (<HELIX_TEST_TREES>/<tree> in the container),
# whose build/ persists, so a run rebuilds only what changed. Each mirror has its
# own lock: two trees run at once, two runs of one tree queue. Every run prints
# and logs the HEAD it started from and whether the tree was dirty, with a hash
# of the difference, since a dirty verdict is not one anybody else can reproduce.
#
# A mirror's file times are the test host's own: the sync compares content
# (rsync -c) and does not carry the local times, so a file is rewritten, and
# stamped with the host's clock, exactly when its bytes change. That is what
# lets make trust a build/ it did not write.
#
# A tree's first run seeds its mirror from the warm mirror nearest in history
# (fewest commits between the two HEADs; each mirror records the HEAD it last
# ran), copied with cp --reflink=auto, which on a ZFS or btrfs host shares the
# blocks instead of copying them. The sync then makes the files exact and make
# rebuilds what differs, instead of building the whole tree cold.
# HELIX_TEST_SEED=0 skips it.
#
#   scripts/test-host-run.sh --commit sweep    # the pushed HEAD, in the shared checkout
#   scripts/test-host-run.sh --prune [DAYS]    # remove mirrors and mutate checkouts unused for DAYS (14)
#   scripts/test-host-run.sh --drop TREE       # remove one tree's mirror and mutate checkout
#   scripts/test-host-run.sh --probe           # exit 0 when offloading to the test host pays
#
# A run that creates a mirror or a mutate checkout also prunes those unused for
# HELIX_TEST_PRUNE_DAYS (14; 0 never), so the copies do not accumulate.
#
# --commit runs a pushed commit in the shared checkout (HELIX_TEST_WORKDIR)
# instead, for a verdict someone else must be able to reproduce. mutate always
# runs the pushed commit too, since mutate_diff.py reads git history and a
# mirror is files only, but in a checkout of this tree's own
# (<parent of HELIX_TEST_TREES>/mutate/<tree>), so two trees mutate at once.
# Its first run copies the most recently used checkout, build/ included.
#
# Every run waits for the host's one-minute load to fall under its ceiling
# before it starts, and refuses after an hour over it. The ceiling is four
# fifths of the host's logical CPUs (57 on a 72-thread host), which leaves the
# rest for whoever else uses it; at the full count a run starts on a host that
# is already saturated. A host whose jobpool daemon is running shares its CPUs
# among the builds itself, so there a full pool reads as a high load, and the
# default ceiling would hold back whichever run arrived last until the others
# had drained it: with no ceiling named, such a run does not wait.
# HELIX_TEST_MAX_LOAD names another ceiling, which holds beside a pool too, or
# 0 for no wait. A host whose load cannot be read does not hold a run back.
#
# The patched submodules are mirrored as they are on disk, patches applied,
# not pristine: `make reapply-patches` resets them with git, which a mirror
# has none of, and the build's marker check confirms each patch's effect by
# text search, which works on a plain file tree.
#
# Configuration comes from the build-hosts file (scripts/lib/build_hosts.sh),
# environment first. HELIX_TEST_HOST has no default: unset, every command
# refuses and names the file to put it in.
set -euo pipefail

# A Mac in idle sleep drops the ssh link and stalls the run, so hold it awake.
if [ "$(uname)" = Darwin ] && [ -z "${HELIX_TEST_AWAKE:-}" ] && command -v caffeinate >/dev/null; then
    # caffeinate searches PATH for a bare name, which `bash test-host-run.sh` passes.
    case "$0" in */*) _self=$0 ;; *) _self=./$0 ;; esac
    HELIX_TEST_AWAKE=1 exec caffeinate -is "$_self" "$@"
fi

# shellcheck source-path=SCRIPTDIR source=lib/build_hosts.sh
. "$(dirname "${BASH_SOURCE[0]}")/lib/build_hosts.sh"
# The stopping rule job_kill_snippet ships into the container.
STOP_PROCS_LIB="$(dirname "${BASH_SOURCE[0]}")/lib/stop_procs.sh"
# shellcheck source-path=SCRIPTDIR source=lib/ccache_shared.sh
. "$(dirname "${BASH_SOURCE[0]}")/lib/ccache_shared.sh"

HOST="${HELIX_TEST_HOST:-}"
CONTAINER="${HELIX_TEST_CONTAINER:-helix-test}"
# safe.directory for every git in a container exec, set without writing config.
GIT_SAFE_ENV="-e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e 'GIT_CONFIG_VALUE_0=*'"
WORKDIR="${HELIX_TEST_WORKDIR:-/work/helixscreen}"       # the --commit checkout
# On the test host, relative to the ssh user's home unless absolute; it is the
# same directory the container sees as TREES.
TREES_HOST="${HELIX_TEST_TREES_HOST:-helix-test/trees}"
TREES="${HELIX_TEST_TREES:-/work/trees}"                 # TREES_HOST, in the container
CCACHE="${HELIX_TEST_CCACHE:-/work/ccache}"              # in the container
LOCK_DIR="${HELIX_TEST_LOCK_DIR:-/tmp}"                  # on the test host
# Locks in LOCK_DIR: <prefix>.tree-<tree>.lock (a mirror), <prefix>.mutate-<tree>.lock
# (a mutate checkout) and <prefix>.global.lock (no jobpool). --commit takes
# COMMIT_LOCK_PREFIX-<checkout>.lock instead, the name zeus-run.sh (still in
# older worktrees) takes for the same checkout: both reset it, so both must take
# one lock.
LOCK_PREFIX=helix-test-host-run
COMMIT_LOCK_PREFIX=helix-zeus-run
MANIFEST=.helix-mirror-files                             # in each mirror: what the last sync sent
HEAD_FILE=.helix-mirror-head                             # in each mirror: the HEAD its last run synced
SEED="${HELIX_TEST_SEED:-1}"                             # 0: a new mirror or mutate checkout starts cold
PRUNE_DAYS="${HELIX_TEST_PRUNE_DAYS:-14}"                # 0: creating one never prunes the others
# The container mounts the parent of TREES_HOST at the parent of TREES
# (test-host-setup.sh), so a container path under WORK has a host path under
# WORK_HOST. Mutate checkouts sit beside the mirrors.
WORK_HOST=$(dirname "$TREES_HOST")
WORK=$(dirname "$TREES")
MUTATE_HOST=$WORK_HOST/mutate
MUTATE=$WORK/mutate
RSYNC_PATH="sudo -n rsync"                               # the container writes mirrors as root
SHARD_ARTIFACTS=build/shard-artifacts                    # failing shard logs, mirror-relative
# BatchMode: never a password prompt. The keepalives bound a link that dies
# mid-run, at a minute: a cross-site link to a host saturated by a cold build
# can go unanswered for well over ten seconds and still be alive, and dropping
# it throws away the run's verdict. ConnectTimeout bounds one that never answers;
# a slow link raises it with the same setting that lets the host probe wait longer.
SSH_OPTS=(-o "ConnectTimeout=${HELIX_HOST_PROBE_SECS:-3}" -o BatchMode=yes -o ServerAliveInterval=5 -o ServerAliveCountMax=12)
MAX_LOAD="${HELIX_TEST_MAX_LOAD:-}"                      # empty: 4/5 of the host's CPUs; 0: never wait
LOAD_POLL_SECS="${HELIX_TEST_LOAD_POLL_SECS:-60}"        # between load checks on a busy host
LOAD_WAIT_SECS="${HELIX_TEST_LOAD_WAIT_SECS:-3600}"      # how long a run waits before it refuses
LOADAVG_FILE="${HELIX_TEST_LOADAVG_FILE:-/proc/loadavg}" # on the test host
ORPHAN_POLL_SECS="${HELIX_TEST_ORPHAN_POLL_SECS:-30}"    # how often to re-check an orphaned build
RECONNECT_SECS="${HELIX_TEST_RECONNECT_SECS:-900}"       # how long a dropped job follow keeps reconnecting
RECONNECT_PAUSE_SECS="${HELIX_TEST_RECONNECT_PAUSE_SECS:-5}"  # between reconnect attempts
KILL_GRACE_SECS="${HELIX_TEST_KILL_GRACE_SECS:-15}"      # TERM to KILL, stopping a job's processes
CLIENT_GRACE_SECS="${HELIX_TEST_CLIENT_GRACE_SECS:-$((RECONNECT_SECS + 60))}"  # no ping this long: stop the job
CLIENT_GONE_SECS="${HELIX_TEST_CLIENT_GONE_SECS:-30}"    # the run's connection closed this long ago: stop the job
WATCHDOG_POLL_SECS="${HELIX_TEST_WATCHDOG_POLL_SECS:-5}" # how often the watchdog looks
PING_SECS="${HELIX_TEST_PING_SECS:-2}"                   # between the run's pings to its follow
MAIN_PID=$$

# --probe: offloading pays when the test host is on the LAN, or when the bytes
# this run would send cross the link in under PROBE_MAX_SYNC_SECS.
PROBE_LAN_RTT_MS=5
PROBE_MAX_SYNC_SECS=15
PROBE_PAYLOAD_BYTES=1048576                              # what --probe times to measure the link

# The sweep's shard count is pinned to the local gate's 96: the count decides
# which tests share a process, so a host's own core count would judge a
# grouping nobody runs locally.
SWEEP_NPROCS=96

# Submodules whose untracked files are source: lvgl, libhv and lua hold the
# files their patches create, helix-xml is edited directly. Untracked files in
# the others are the local toolchain's build output.
SOURCE_SUBMODULES="lib/lvgl lib/libhv lib/lua lib/helix-xml"
# The one submodule edited directly; dirt in the others derives from patches/.
EDITED_SUBMODULE=lib/helix-xml

# On a ZFS host the ARC holds most of the RAM and gives it back through gradual
# kernel reclaim, which a burst of compilers can outrun; with no swap the
# overshoot goes straight to the OOM killer and a compile dies with no error
# text. The zfs_arc_sys_free module parameter makes ZFS hold that much RAM free
# ahead of time, so a build starts into memory that is already free. The run
# warns when the parameter is below SYS_FREE_FLOOR_GB; a host without ZFS has
# no parameter and gets no warning.
#
# The job count comes from MemAvailable, or from the host's jobpool, which
# sizes itself from MemAvailable too. A compile peaks near 400 MB, ASAN
# included, so no single process is the problem - the total is.
SYS_FREE_FLOOR_GB=32
GB_PER_JOB="${HELIX_TEST_GB_PER_JOB:-1}"      # asan overrides to 1.5 below

# When jobpool is installed on the test host, the container's make draws from
# the host's machine pool instead of a -j of its own, so two runs (or a run and
# anything else pooled there) share the cores. The pool's state dir has to sit
# inside a directory the container already mounts (STATE_DIR in the host's
# jobpool conf). Without it the run sizes -j from memory. Resolved on the host.
JOBPOOL_BIN="${HELIX_TEST_JOBPOOL:-\$HOME/.local/bin/jobpool}"   # the host's $HOME

# mutate is background work and yields to everything else on the test host. A
# gate, sweep or tagged run blocks someone; a mutation run only has to finish
# eventually. Its container shell lowers itself to SCHED_IDLE, nice 19 and idle
# I/O before the command starts, and every compiler and test process inherits
# that, so the scheduler gives it only the cores nothing else wants. It stays
# out of the jobpool too: a starved process holding a pool token would keep
# that token from the gate it is yielding to. docker exec starts its process
# from the container runtime, not as a child of the host's shell, so a nice or
# chrt on the host side never reaches it; this runs inside. Each of the three
# is tried on its own, so one that is missing or refused leaves the others in
# force. No single quote: it is spliced into a single-quoted remote command.
YIELD_PRIORITY='_unlowered=""; chrt -i -p 0 $$ >/dev/null 2>&1 || _unlowered="$_unlowered chrt"; renice -n 19 -p $$ >/dev/null 2>&1 || _unlowered="$_unlowered renice"; ionice -c 3 -p $$ >/dev/null 2>&1 || _unlowered="$_unlowered ionice"; [ -z "$_unlowered" ] || echo "→ could not lower this background job with:$_unlowered; it competes with gates more than it should"; '
YIELD=0

# Gates outrank every other run on the test host. A run that is not part of a
# gate (a tag run, an exec, a sweep or sanitizer run by hand) lowers its
# container shell to nice 19 before its command starts, and its compilers and
# tests inherit that, so a gate's build and shards get the CPU when both want
# it. land-gate.sh marks its own runs with HELIX_TEST_GATE=1. This is the one
# switch: HELIX_TEST_GATE_PRIORITY=0 leaves every run at the container's own
# priority. Raising a priority needs CAP_SYS_NICE, which the container lacks,
# so the others step down rather than the gate stepping up. No single quote:
# it is spliced into a single-quoted remote command.
GATE_PRIORITY="${HELIX_TEST_GATE_PRIORITY:-1}"
DEFER_TO_GATES='renice -n 19 -p $$ >/dev/null 2>&1 || echo "[$(date +%H:%M:%S)] test-host: renice refused, so this run competes with gates at its own priority"; '

usage() { awk 'NR > 1 && /^set -euo/ { exit } NR > 1' "$0" | sed 's/^# \?//'; exit 2; }

# A tree name is spliced into scripts that run on the test host, so it is held to a
# plain name: no quoting characters, no glob, no path.
valid_tree_name() { # <name>
    [[ "$1" =~ ^[A-Za-z0-9._-]+$ ]] && [ "$1" != . ] && [ "$1" != .. ]
}

# The NUL-separated list of files a mirror holds, relative to the tree root:
# tracked files through every submodule, plus untracked files that are not
# ignored in the superproject and in SOURCE_SUBMODULES. build/, .worktrees/
# and every other ignored path stay home.
mirror_file_list() {
    git ls-files -z --recurse-submodules
    git ls-files -z -o --exclude-standard
    local sub f
    for sub in $SOURCE_SUBMODULES; do
        [ -d "$sub" ] || continue
        git -C "$sub" ls-files -z -o --exclude-standard | while IFS= read -r -d '' f; do
            printf '%s/%s\0' "$sub" "$f"
        done
    done
}

# rsync the listed files into this tree's mirror. A worktree's shared lib/
# entries are symlinks into the main tree; the listed paths run through them,
# and rsync creates those leading directories as real directories. Tracked
# symlinks are relative and inside the tree, so they stay links.
# --delete-missing-args because a tracked file deleted but not yet committed
# is still listed. The container writes the mirror as root, so the far side
# runs under sudo.
# --force lets a directory give way to a file of the same name. Exit 24 is
# files that vanished mid-transfer, which a tree being edited always risks: the
# next sync settles them, so it is not a failure.
# -c --no-times: a file is compared by content and, when it differs, written
# with the test host's time, never the local one. A local time can be older
# than the mirror's object for that file (a seeded mirror, a checkout that
# restored an old time, two clocks), and make would then keep the stale object.
# Checksumming costs a few seconds a run; a missed rebuild costs a wrong verdict.
sync_files() { # <list file> [rsync args...]
    local list=$1 rc=0; shift
    rsync -a --no-times -c --mkpath --force --from0 --files-from="$list" --delete-missing-args \
        -e "ssh ${SSH_OPTS[*]}" --rsync-path="$RSYNC_PATH" "$@" ./ "$HOST:$TREES_HOST/$TREE/" || rc=$?
    [ "$rc" -eq 24 ] && return 0
    return "$rc"
}

# The remote snippet that starts the container when a NAS reboot left it
# stopped. Starting is idempotent and costs nothing when it is already up.
# The host command that prints, from inside the container, what it may still
# allocate in kB (lib/mem_available.sh). The script travels in the command, as
# ccache_shared_cmd's does, so it is this tree's copy whatever the container has.
container_mem_cmd() {
    local b64
    b64=$( { cat "$(dirname "${BASH_SOURCE[0]}")/lib/mem_available.sh"; echo helix_mem_available_kb; } |
        base64 | tr -d '\n') || return 1
    printf 'sudo -n docker exec %q bash -lc %q' "$CONTAINER" "echo $b64 | base64 -d | sh"
}

container_up() {
    cat <<SNIPPET
if ! sudo -n docker ps --format '{{.Names}}' | grep -qx "$CONTAINER"; then
    echo "→ container $CONTAINER is not running; starting it"
    sudo -n docker start "$CONTAINER" >/dev/null || {
        echo "✗ could not start container $CONTAINER on \$(hostname)" >&2
        exit 1
    }
fi
SNIPPET
}

# The remote snippet that applies scripts/ccache-shared-config.sh to the
# container's cache, then checks it covers <dir>, the directory this run builds
# in. Every mirror, mutate checkout and the --commit checkout share CCACHE, and
# base_dir=WORK is what lets them reuse each other's compiles. It runs on every
# run, so a host set up before the settings existed corrects itself and none
# can drift.
ccache_shared() { # <container dir>
    cat <<SNIPPET
$(ccache_shared_cmd "$CONTAINER" "$CCACHE" apply "$WORK" "$HELIX_TEST_CCACHE_SIZE") | sed -n 's/^ *\(.*(was .*\)/→ ccache \1/p' ||
    echo "⚠ could not apply the shared ccache settings in $CONTAINER" >&2
$(ccache_shared_cmd "$CONTAINER" "$CCACHE" check "$1") || true
SNIPPET
}

# The remote command that succeeds while a make in the container has its cwd
# in <dir>. <dir> is spliced as remote shell text inside double quotes, so it
# may name a variable of the remote script.
live_make_in() { # <container dir>
    printf '%s' "sudo -n docker exec -w / \"$CONTAINER\" bash -lc 'for p in \$(pgrep -x -r R,S,D,T,t make); do case \"\$(readlink /proc/\$p/cwd)\" in '\"$1\"'|'\"$1\"'/*) exit 0 ;; esac; done; exit 1'"
}

# The remote snippet that waits for a seeding copy into <tree> to finish. The
# copying shell holds <prefix>.seed-<kind>-<tree>.lock for its whole life, and it
# outlives a client that was killed mid-copy, so whatever touches that tree
# next waits here instead of racing its cp and mv.
seed_lock_wait() { # <kind: tree|mutate> <tree>
    cat <<SNIPPET
exec 6>>"$LOCK_DIR/$LOCK_PREFIX.seed-$1-$2.lock"
if ! flock -n 6; then
    echo "→ a copy into $2 is still running on \$(hostname); waiting for it" >&2
    flock 6
fi
SNIPPET
}

# The remote snippet that waits out any make whose cwd is in RUNDIR. A run
# whose ssh side died leaves its build running in the container while the lock
# is already released, and changing files under that build is the corruption
# the lock exists to prevent; another tree's build is not ours to wait for.
# Zombies are excluded: an interrupted run's make is reparented to the
# container's PID 1, which never reaps it, so counting it would wait forever.
orphan_wait() {
    cat <<SNIPPET
while $(live_make_in "$RUNDIR"); do
    echo "→ orphaned build still running in $CONTAINER; waiting"
    sleep $ORPHAN_POLL_SECS
done
SNIPPET
}

# Everything that changes the mirror before the sync, under the tree lock: the
# orphan wait, then the delete of what the last sync sent and this one will not,
# and of any directory that leaves empty, then the new list replaces the old.
# Stale paths go before rsync runs so a path
# that changed kind (file to directory) is free for it. One that is already a
# directory (a sync interrupted mid-way) fails its rm and is left for rsync's
# --force. Interrupted anywhere, the list on the test host still names every file a sync
# put there.
prepare_mirror() { # <list file>
    rsync -a -e "ssh ${SSH_OPTS[*]}" --mkpath --rsync-path="$RSYNC_PATH" "$1" "$HOST:$TREES_HOST/$TREE/$MANIFEST.new"
    # shellcheck disable=SC2087  # the paths and snippets resolve here
    ssh "${SSH_OPTS[@]}" "$HOST" bash -se <<REMOTE
set -euo pipefail
$(container_up)
$(seed_lock_wait tree "$TREE")
$(orphan_wait)
cd "$TREES_HOST/$TREE"
# A mirror with no HEAD_FILE was synced with local file times, which can be
# older than its objects for files that changed, and a content-compared sync
# never rewrites a file whose bytes already match. Stamping every synced file
# now costs one rebuild (ccache serves most of it) and makes the build exact.
if [ -d build ] && [ ! -e $HEAD_FILE ] && [ -f $MANIFEST ]; then
    echo "→ $TREE's mirror predates content-compared syncs: rebuilding it once" >&2
    sudo -n xargs -0 -r touch -c -h -- < $MANIFEST || true
fi
if [ -f $MANIFEST ]; then
    # What the last sync sent and this one will not goes. So does a directory
    # that held nothing else, and the one above it, up to the first that still
    # holds something: no sync brings an empty directory back. The list sits
    # outside the mirror: the container owns that, and this shell is the
    # ssh user's, which writes there through sudo or not at all.
    stale=\$(mktemp "${TMPDIR:-/tmp}/helix-mirror-stale.XXXXXX")
    trap 'rm -f "\$stale"' EXIT
    LC_ALL=C comm -z -23 <(LC_ALL=C sort -z $MANIFEST) <(LC_ALL=C sort -z $MANIFEST.new) > "\$stale"
    sudo -n xargs -0 -r rm -f -- < "\$stale" || true
    while IFS= read -r -d '' p; do
        case \$p in */*) ;; *) continue ;; esac
        d=\${p%/*}
        while [ "\$d" != . ] && sudo -n rmdir -- "\$d" 2>/dev/null; do d=\${d%/*}; done
    done < "\$stale"
    rm -f "\$stale"
    trap - EXIT
fi
sudo -n mv $MANIFEST.new $MANIFEST
REMOTE
}

# Removes mirrors under TREES_HOST and mutate checkouts under MUTATE_HOST: those
# named, or with no names, those whose last run is older than DAYS (a mirror's
# sync rewrites its manifest, a mutate run rewrites the checkout's index). One
# whose lock is held is in use and stays.
remove_mirrors() { # <days|-> [tree...]
    local days=$1 n; shift
    for n in "$@"; do valid_tree_name "$n" || { echo "✗ '$n' is not a tree name" >&2; return 2; }; done
    # shellcheck disable=SC2087  # DAYS, the names and the paths resolve here
    ssh "${SSH_OPTS[@]}" "$HOST" bash -se <<REMOTE
set -uo pipefail
rc=0
# mutate_diff.py's worker copies sit beside the checkout as .<tree>.mutate-w<i>.
drop_workers() { # <root> <name>
    local w found=
    for w in "\$1/.\$2.mutate-w"*; do
        [ -d "\$w" ] || continue
        sudo -n rm -rf -- "\$w" || { echo "✗ could not remove \$w" >&2; rc=1; continue; }
        found=1
    done
    [ -z "\$found" ] || echo "→ removed mutate worker copies \$2"
}
sweep() { # <root> <lock kind> <stamp, relative> <what> [name...]
    local root=\$1 kind=\$2 stamp_rel=\$3 what=\$4 d name stamp lock
    shift 4
    [ \$# -gt 0 ] || set -- "\$root"/*/
    for d in "\$@"; do
        name=\$(basename "\$d")
        d="\$root/\$name"
        if [ ! -d "\$d" ]; then
            # A mutate run that died mid-copy leaves its worker copies with no
            # checkout beside them, and the next run refuses to reuse them.
            [ -n "$*" ] && [ "\$kind" = mutate ] && drop_workers "\$root" "\$name"
            [ -z "$*" ] || [ "\$kind" != tree ] || echo "→ no \$what \$name"
            continue
        fi
        # <tree>+seeding is a copy in progress, or one a dead run left behind.
        case "\$name" in *+*) [ -n "\$(find "\$d" -maxdepth 0 -mmin +1440)" ] || continue ;; esac
        if [ "$days" != - ]; then
            stamp="\$d/\$stamp_rel"; [ -e "\$stamp" ] || stamp="\$d"
            [ -n "\$(find "\$stamp" -maxdepth 0 -mmin +$(( ${days/-/0} * 1440 )))" ] || continue
        fi
        lock="$LOCK_DIR/$LOCK_PREFIX.\$kind-\$name.lock"
        exec 9>>"\$lock"
        if ! flock -n 9; then
            echo "→ kept \$what \$name: in use (\$(tail -n 1 "\$lock"))"
            [ -z "$*" ] || rc=1
        elif sudo -n rm -rf -- "\$d"; then
            echo "→ removed \$what \$name"
            [ "\$kind" != mutate ] || drop_workers "\$root" "\$name"
        else
            echo "✗ could not remove \$d" >&2; rc=1
        fi
        exec 9>&-
    done
}
sweep "$TREES_HOST" tree $MANIFEST mirror $*
sweep "$MUTATE_HOST" mutate .git/index "mutate checkout" $*
exit \$rc
REMOTE
}

# The root half of seeding: copy <src> to <dst> through <dst>+seeding, so an
# interrupted copy never looks like a mirror, and point every text file in its
# build/ (dependency files, compile-command fragments) at <dst>'s own path
# in the container. A build file naming the source's path would hand make the
# source's dependency graph. '+' is not in a tree name, so the temporary name
# cannot collide with a real tree.
seed_copy_snippet() {
    cat <<'SNIPPET'
seed_copy() { # <src> <dst> <src in the container> <dst in the container>
    set -e
    local tmp="$2+seeding" re f t
    rm -rf -- "$tmp" "$2"
    mkdir -p -- "$(dirname "$2")"
    cp -a --reflink=auto -- "$1" "$tmp"
    # The copy's age is now, not the source's last run, for a prune that
    # meets it mid-copy or once it is in place.
    touch -c -- "$tmp/.helix-mirror-files" "$tmp/.git/index"
    # One python3 process rewrites every file that names the source's path
    # (a mirror has about 10,000), so the cost is reading them, not starting
    # a process per file. Each keeps its modification time to the nanosecond.
    {
        [ ! -d "$tmp/build" ] || grep -rIlZF -- "$3" "$tmp/build" || true
        [ ! -f "$tmp/compile_commands.json" ] || printf '%s\0' "$tmp/compile_commands.json"
    } | python3 -c '
import os, re, sys
src, dst = (os.fsencode(a) for a in sys.argv[1:3])
path_end = re.compile(re.escape(src) + rb"(?=[^A-Za-z0-9._+-]|$)", re.M)
for p in sys.stdin.buffer.read().split(b"\0"):
    if not p:
        continue
    st = os.stat(p)
    with open(p, "rb") as f:
        old = f.read()
    new = path_end.sub(lambda m: dst, old)
    if new != old:
        with open(p, "r+b") as f:
            f.write(new)
            f.truncate()
    os.utime(p, ns=(st.st_atime_ns, st.st_mtime_ns))
' "$3" "$4"
    mv -T -- "$tmp" "$2"
}
SNIPPET
}

# Orders seed candidates, best first: those whose HEAD this repository knows,
# by the commits between it and ours (both sides of the fork), then the rest by
# their last run, newest first.
rank_seeds() { # stdin: "<name> <head|-> <epoch>" lines
    local name head stamp d
    while read -r name head stamp; do
        d=""
        if [ "$head" != - ] && git cat-file -e "$head^{commit}" 2>/dev/null; then
            d=$(git rev-list --count "HEAD...$head" 2>/dev/null) || d=""
        fi
        if [ -n "$d" ]; then echo "0 $d $(( -stamp )) $name"; else echo "1 0 $(( -stamp )) $name"; fi
    done | sort -k1,1n -k2,2n -k3,3n | awk '{ print $4 }'
}

# A tree with no build/ in its mirror copies the nearest warm one first. A
# candidate has a linked helix-tests (a build that got that far) and is not
# mid-run (its lock is free); a busy one is passed over rather than waited for.
# With none, the run builds cold, as it would have anyway.
seed_mirror() {
    local cands order t0 out
    # shellcheck disable=SC2087  # the paths resolve here
    cands=$(ssh "${SSH_OPTS[@]}" "$HOST" bash -se <<REMOTE
set -uo pipefail
$(seed_lock_wait tree "$TREE")
cd "$TREES_HOST" 2>/dev/null || exit 0
[ ! -d "$TREE/build" ] || { echo WARM; exit 0; }
[ "$SEED" != 0 ] || { echo OFF; exit 0; }
for d in */; do
    n=\${d%/}
    case "\$n" in "$TREE"|*+*) continue ;; esac
    # A mirror without HEAD_FILE has not yet had its rebuild under
    # content-compared syncs (prepare_mirror), so its objects are not trusted.
    [ -e "\$n/build/bin/helix-tests" ] && [ -e "\$n/$HEAD_FILE" ] || continue
    printf '%s %s %s\n' "\$n" "\$(head -c 40 "\$n/$HEAD_FILE" 2>/dev/null || echo -)" "\$(stat -c %Y "\$n/$MANIFEST" 2>/dev/null || echo 0)"
done
REMOTE
) || return 0
    case "$cands" in WARM*|OFF*) return 0 ;; "") echo "→ no warm mirror on $HOST to seed $TREE from: building cold"; return 0 ;; esac
    order=$(printf '%s\n' "$cands" | rank_seeds | tr '\n' ' ')
    t0=$(date +%s)
    # shellcheck disable=SC2087  # the names and the paths resolve here
    out=$(ssh "${SSH_OPTS[@]}" "$HOST" bash -se <<REMOTE
set -uo pipefail
$(seed_copy_snippet)
$(seed_lock_wait tree "$TREE")
dst="$TREES_HOST/$TREE"
[ ! -d "\$dst/build" ] || exit 0
for n in $order; do
    exec 7>>"$LOCK_DIR/$LOCK_PREFIX.tree-\$n.lock"
    if ! flock -n 7; then echo "→ seed candidate \$n is busy; trying the next" >&2; exec 7>&-; continue; fi
    # A free lock is not an idle tree: a run whose ssh died leaves its make
    # writing there, and a copy would take its half-written files.
    if $(live_make_in "$TREES/\$n"); then echo "→ seed candidate \$n has an orphaned build running; trying the next" >&2; exec 7>&-; continue; fi
    if sudo -n bash -c "\$(declare -f seed_copy); "'seed_copy "\$@"' _ "$TREES_HOST/\$n" "\$dst" "$TREES/\$n" "$TREES/$TREE"; then
        echo "SEEDED \$n"; exit 0
    fi
    echo "✗ copying mirror \$n failed; trying the next" >&2
    exec 7>&-
done
REMOTE
) || true
    case "$out" in
        *"SEEDED "*) echo "→ seeded $TREE's mirror from ${out##*SEEDED } in $(( $(date +%s) - t0 ))s"
                     prune_after_create ;;
        *)           echo "→ no idle warm mirror to seed $TREE from: building cold" ;;
    esac
}

# Creating a copy is when disk use grows, so that is when the stale ones go.
prune_after_create() {
    [ "$PRUNE_DAYS" != 0 ] || return 0
    remove_mirrors "$PRUNE_DAYS" | sed 's/^→ removed /→ pruned (unused for '"$PRUNE_DAYS"' days) /' | grep -v '^→ kept ' || true
}

# A mutate checkout that does not exist yet copies the most recently used one
# (another tree's, or the shared --commit checkout), whose build/ is warm and
# whose index git refreshes rather than rewriting every file. Busy ones are
# passed over; when every one is busy the run waits for the newest. With
# HELIX_TEST_SEED=0 it is cloned from origin instead and builds cold.
seed_mutate_checkout() {
    local t0 out
    t0=$(date +%s)
    # shellcheck disable=SC2087  # the names and the paths resolve here
    out=$(ssh "${SSH_OPTS[@]}" "$HOST" bash -se <<REMOTE
set -uo pipefail
$(seed_copy_snippet)
$(seed_lock_wait mutate "$TREE")
dst="$MUTATE_HOST/$TREE"
[ ! -d "\$dst/.git" ] || exit 0
[ "$SEED" != 0 ] || { echo OFF; exit 0; }
shared="$WORK_HOST${WORKDIR#"$WORK"}"
lock_of() { # <host path>
    if [ "\$1" = "\$shared" ]; then echo "$LOCK_DIR/$COMMIT_LOCK_PREFIX-$(basename "$WORKDIR").lock"
    else echo "$LOCK_DIR/$LOCK_PREFIX.mutate-\$(basename "\$1").lock"; fi
}
ctr_of() { # <host path>
    if [ "\$1" = "\$shared" ]; then echo "$WORKDIR"; else echo "$MUTATE/\$(basename "\$1")"; fi
}
cands=()
while IFS= read -r g; do
    c=\${g%/.git}
    [ "\$c" != "\$dst" ] && [ "\$c" = "\${c%+seeding}" ] && cands+=("\$c")
done < <(ls -1dt "$MUTATE_HOST"/*/.git "\$shared/.git" 2>/dev/null)
[ \${#cands[@]} -gt 0 ] || { echo "NONE"; exit 0; }
pick=""
for c in "\${cands[@]}"; do
    exec 7>>"\$(lock_of "\$c")"
    if flock -n 7; then
        _c=\$(ctr_of "\$c")
        if ! $(live_make_in "\$_c"); then pick=\$c; break; fi
        echo "→ \$(basename "\$c") has an orphaned build running; trying the next" >&2
    fi
    exec 7>&-
done
if [ -z "\$pick" ]; then
    pick=\${cands[0]}
    echo "→ every mutate checkout is busy; waiting for \$(basename "\$pick") to copy it" >&2
    exec 7>>"\$(lock_of "\$pick")"
    flock 7
fi
sudo -n bash -c "\$(declare -f seed_copy); "'seed_copy "\$@"' _ "\$pick" "\$dst" "\$(ctr_of "\$pick")" "$RUNDIR" &&
    echo "SEEDED \$(basename "\$pick")"
REMOTE
) || true
    case "$out" in
        *"SEEDED "*) echo "→ seeded $RUNDIR from ${out##*SEEDED } in $(( $(date +%s) - t0 ))s"
                     prune_after_create ;;
        OFF*)        clone_mutate_checkout ;;
        *NONE*)      echo "✗ no checkout on $HOST to copy for $RUNDIR: run scripts/test-host-setup.sh --commit-checkout" >&2
                     return 1 ;;
        "")          ;;
        *)           echo "✗ could not create $RUNDIR on $HOST" >&2; return 1 ;;
    esac
}

# A fresh clone, in the container as test-host-setup.sh --commit-checkout makes
# the shared one: no build/, so the run builds cold.
clone_mutate_checkout() {
    local url
    url=$(git remote get-url origin 2>/dev/null) ||
        { echo "✗ this tree has no origin remote to clone $RUNDIR from" >&2; return 1; }
    echo "→ HELIX_TEST_SEED=0: cloning $RUNDIR from $url, starting cold"
    # shellcheck disable=SC2029  # the container, url and path resolve here
    ssh "${SSH_OPTS[@]}" "$HOST" "sudo -n docker exec $GIT_SAFE_ENV $(printf '%q ' "$CONTAINER" git clone -q --recurse-submodules "$url" "$RUNDIR")" ||
        { echo "✗ could not clone $RUNDIR on $HOST" >&2; return 1; }
}

# The remote snippet defining helix_job_kill, the one way anything stops a
# job's processes in the container: cancel_job, the job's own exit, and the
# watchdog. A process belongs to the job when its environment carries
# HELIX_TEST_JOB=<tag> (every docker exec of the job passes it, and every child
# inherits it), or when its cwd is in the job's directory or in a mutate worker
# copy beside it (<parent>/.<name>.mutate-w<i>). Each gets TERM once, so make
# deletes the target it was writing and mutate_diff.py restores its tree; what
# is left after <grace> seconds gets KILL. It returns once none is left, or
# fails after <grace> + 10 seconds naming the survivors. A zombie has no
# environment and no cwd, so it never counts. No single quote: the container
# half is itself single-quoted.
#
# The stopping rule, a make TERM'd only once it has no child left, is
# scripts/lib/stop_procs.sh, which land-gate.sh's stop_lanes shares.
job_kill_snippet() {
    cat <<'SNIPPET'
# An empty <dir> matches by tag alone.
helix_job_kill() { # <container> <tag> <dir> <grace>
    sudo -n docker exec -w / "$1" sh -c '
tag=$1 dir=$2 grace=$3 w="${2%/*}/.${2##*/}.mutate-w"
pids() {
    { grep -lzx "HELIX_TEST_JOB=$tag" /proc/[0-9]*/environ 2>/dev/null | cut -d/ -f3
      [ -z "$dir" ] || find /proc/[0-9]*/cwd -maxdepth 0 \( -lname "$dir" -o -lname "$dir/*" -o -lname "$w*" \) 2>/dev/null | cut -d/ -f3
    } | sort -un
}
SNIPPET
    cat "$STOP_PROCS_LIB"
    cat <<'SNIPPET'
stop_procs "$grace" || exit 1
[ "$stop_procs_stopped" -eq 0 ] || echo "→ stopped $stop_procs_stopped process(es) of $tag in the container"
' helix-job-kill "$2" "$3" "$4"
}
SNIPPET
}

# The remote snippet defining helix_job_watchdog, which runs on the test host
# beside every job, outside the job's process group, until the job is over:
#   - the job wrapper writes its status, or the job directory is collected or
#     cancelled: it makes sure nothing of the job is left, and exits;
#   - the wrapper dies without a status (killed): it stops what the wrapper
#     left in the container;
#   - no run follows the job any more: it stops the job and removes its
#     directory, keeping the log beside it as <job dir>.log. That run has
#     given up reconnecting by then, so nobody else would collect it.
# Once the job writes <job>/pooled (the host's jobpool, when it joined the
# pool), the watchdog keeps a jobpool consumer registered for as long as it
# lives itself, which is until no process of the job is left: the daemon's
# leak repair refills the pool whenever it sees no live consumer, and an
# orphaned make in the container, which it cannot see, would take every refill.
# A following run pings its connection every PING_SECS; the follow touches
# <job>/heartbeat for each ping and writes the time to <job>/client-gone when
# the connection's input closes, which is the run going away. A link that goes
# silent closes nothing, so that case waits <client grace>, long enough for the
# run's own reconnects to come back.
watchdog_snippet() {
    cat <<'SNIPPET'
helix_job_watchdog() { # <job dir> <container> <tag> <dir> <kill grace> <client grace> <gone grace> <poll> [<tree lock> <its hold shell's pid>]
    local job=$1 ctr=$2 tag=$3 dir=$4 kg=$5 cg=$6 gg=$7 poll=$8 lock=${9-} hold=${10-} pid now hb gone why anchor="" held
    while sleep "$poll"; do
        if [ -z "$anchor" ] && [ -s "$job/pooled" ]; then
            "$(cat "$job/pooled")" exec -- sh -c 'while kill -0 "$0" 2>/dev/null; do sleep 1; done' "$$" \
                < /dev/null > /dev/null 2>&1 &
            anchor=$!
        fi
        [ -d "$job" ] && [ ! -e "$job/rc" ] || break
        pid=$(cat "$job/pid" 2>/dev/null) || continue
        kill -0 "$pid" 2>/dev/null || break
        now=$(date +%s)
        hb=$(stat -c %Y "$job/heartbeat" 2>/dev/null) || hb=$now
        gone=$(cat "$job/client-gone" 2>/dev/null) || gone=0
        why=""
        if [ $((now - hb)) -ge "$cg" ]; then
            why="no run has followed it for $((now - hb))s"
        elif [ "$gone" -ge "$hb" ] && [ $((now - gone)) -ge "$gg" ]; then
            why="the run that started it went away $((now - gone))s ago"
        fi
        [ -n "$why" ] || continue
        echo "✗ test-host watchdog ($(date '+%F %T')): $why; stopping the job" >> "$job/log"
        helix_job_kill "$ctr" "$tag" "$dir" "$kg" >> "$job/log" 2>&1
        kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null
        mv -f "$job/log" "$job.log" 2>/dev/null
        rm -rf "$job"
        return 0
    done
    # The job is over and its wrapper has let go of the tree lock, so the
    # tree's next job may already be running in <dir>. A process there is
    # this job's only while the lock is free, or still held by this job's own
    # hold shell (the lock's line names its holder's pid), which keeps it
    # until the run's client exits; otherwise the tag alone says.
    (
        if [ -n "$lock" ] && ! flock -n 7; then
            held=$(sed -n 's/^held by pid \([0-9]*\):.*/\1/p' "$lock" 2>/dev/null)
            { [ -n "$hold" ] && [ "$held" = "$hold" ] && kill -0 "$hold" 2>/dev/null; } || dir=""
        fi
        helix_job_kill "$ctr" "$tag" "$dir" "$kg"
    ) 7>>"${lock:-/dev/null}" > /dev/null 2>&1
}
SNIPPET
}

# Takes the lock named <name> on the test host and holds it until this script exits:
# the holder is a remote shell that waits for its stdin to close, which happens
# when this process ends, however it ends. The lock has to cover the sync and
# the job both, and they are two connections, so neither can hold it alone.
# The holder's connection stays bash's own coproc: its pipes are not handed to
# any command this script starts, so the holder sees this script's end and
# nothing that outlives it.
# The holder is also what starts the job (run_detached), and the job inherits
# its lock descriptor: a link that drops kills the holder, but the tree stays
# locked until the job itself has finished.
#
# A link that drops while the holder is still waiting for the lock reconnects,
# as a dropped job follow does, and waits again; RECONNECT_SECS bounds how long
# the host may stay unreachable. Every attempt records its number in the job's
# directory, and an attempt that takes the lock when its number is no longer
# the one recorded gives it back within a second: sshd may not notice a dead
# link for hours, and the old attempt must not keep this run's tree locked
# from the new one, nor take it a second time.
# A host that never answered at all is not retried.
# lock_in and lock_out are the holder connection's descriptors in this shell, from
# the lock being taken to the script's end: run_detached's job line and the read
# of its STARTED go through them.
lock_in=""
lock_out=""

take_lock() { # <lock file name> <what it guards> <holder note>
    local attempt=0 connected=0 down_since="" line rc pid lock_script
    while :; do
        attempt=$((attempt + 1))
        # Built before the connection exists: its snippets run commands, and bash
        # reaps a coproc only while waiting for a command.
        # hold is defined before it is called on the script's last line, so bash
        # has read the whole script by then and its read gets the JOB line.
        lock_script=$(cat <<LOCK
set -eu
mkdir -p "$JOB_DIR"
ATTEMPT="$JOB_DIR/attempt"
echo $attempt > "\$ATTEMPT"
LOCK="$LOCK_DIR/$1"
exec 9>>"\$LOCK"
if ! flock -n 9; then
    echo "→ $2 busy: \$(tail -n 1 "\$LOCK" 2>/dev/null || echo another test-host-run job); waiting"
    flock 9
    echo "→ $2 free; continuing"
fi
# The lock is held here, so the file can be rewritten in place: it stays one
# line no matter how many jobs pass through it.
: > "\$LOCK"
printf 'held by pid %s: %s since %s\n' "\$\$" "$3" "\$(date '+%F %T')" >&9
# Gives the lock back as soon as a later attempt supersedes this one: one whose
# link dropped while it waited, or whose LOCKED was lost with its link.
( while [ "\$(cat "\$ATTEMPT" 2>/dev/null)" = $attempt ]; do kill -0 \$\$ 2>/dev/null || exit 0; sleep 1; done; kill \$\$ ) 9>&- </dev/null >/dev/null 2>&1 &
_watch=\$!
echo LOCKED
$(job_kill_snippet)
$(watchdog_snippet)
hold() {
    if read -r _kw _b64 && [ "\$_kw" = JOB ]; then
        kill \$_watch 2>/dev/null || true
        printf '%s' "\$_b64" | base64 -d > "$JOB_DIR/script"
        _s=""; ! command -v setsid >/dev/null 2>&1 || _s=setsid
        touch "$JOB_DIR/heartbeat"
        # The wrapper keeps fd 9 until the job's status is written; the job's
        # own processes get none of it, so nothing they leave behind (a
        # daemon) can hold the tree.
        # Started from a subshell that exits at once, so it is not this
        # shell's child: the cat below would never reap it.
        (
            # A status over 128 is a signal, which a killed process does not
            # print itself, so the log names it.
            # The log is opened to append: the watchdog writes its reason there while
            # the job still has it open.
            nohup \$_s bash -c 'bash "\$0/script" 9>&- >> "\$0/log" 2>&1; rc=\$?; [ \$rc -le 128 ] || echo "✗ the job ended with status \$rc: something in it was stopped by signal \$((rc - 128))" >> "\$0/log"; echo \$rc > "\$0/rc.new"; mv "\$0/rc.new" "\$0/rc"' "$JOB_DIR" < /dev/null > /dev/null 2>&1 &
            echo \$! > "$JOB_DIR/pid"
        )
        # The watchdog runs in a session of its own, so nothing that kills the
        # job's group kills it.
        (
            nohup \$_s bash -c "\$(declare -f helix_job_kill helix_job_watchdog)"'; helix_job_watchdog "\$@"' _ \
                "$JOB_DIR" "$CONTAINER" "$JOB_TAG" "$RUNDIR" $KILL_GRACE_SECS $CLIENT_GRACE_SECS $CLIENT_GONE_SECS $WATCHDOG_POLL_SECS "\$LOCK" "\$\$" \
                9>&- < /dev/null > /dev/null 2>&1 &
        )
        echo STARTED
    fi
    cat >/dev/null
    # No job started, and no later attempt owns the directory: nothing else
    # will collect it.
    if [ ! -e "$JOB_DIR/pid" ] && [ "\$(cat "\$ATTEMPT" 2>/dev/null)" = $attempt ]; then rm -rf "$JOB_DIR"; fi
}
hold
LOCK
        )
        coproc LOCKER { ssh "${SSH_OPTS[@]}" "$HOST" bash -s 2>&1; }
        pid=${LOCKER_PID-}
        lock_in=${LOCKER[0]:-} lock_out=${LOCKER[1]:-}
        if [ -z "$pid" ] || [ -z "$lock_in" ] || [ -z "$lock_out" ]; then
            echo "✗ could not take the $2 lock on $HOST: the connection was lost as it opened" >&2
            return 1
        fi
        # Bash reaps a coproc, closing its pipes and dropping its array, while a
        # command makes it wait. One that dies as soon as it locks must still be
        # unreaped when its LOCKED is read, so from here to that read nothing but
        # builtins run. A builtin that blocks comes back with it reaped, so the
        # read goes through the numbers taken now: closed, they end the loop like
        # EOF, and nothing reads the array again.
        # SIGPIPE is held off for the write: a connection already gone must not
        # end the runner, and the read reports the lock that could not be taken.
        trap '' PIPE
        printf '%s\n' "$lock_script" >&"$lock_out" || true
        trap - PIPE
        while IFS= read -r line 2>/dev/null <&"$lock_in"; do
            [ "$line" = LOCKED ] && return 0
            printf '%s\n' "$line"
            connected=1
            down_since=""
        done
        rc=0
        wait "$pid" 2>/dev/null || rc=$?
        if [ "$rc" -ne 255 ] || [ "$connected" = 0 ]; then
            echo "✗ could not take the $2 lock on $HOST" >&2
            return 1
        fi
        [ -n "$down_since" ] || down_since=$(date +%s)
        if [ $(( $(date +%s) - down_since )) -ge "$RECONNECT_SECS" ]; then
            echo "✗ $HOST unreachable for ${RECONNECT_SECS}s while waiting for the $2 lock" >&2
            return 1
        fi
        echo "→ lost the connection to $HOST while waiting for the $2 lock (ssh exit $rc); reconnecting" >&2
        sleep "$RECONNECT_PAUSE_SECS"
    done
}

# Runs the script on stdin on the test host detached from this connection, its
# output going to a log there, and follows that log here into stdout and $LOG.
# A build can print nothing for many minutes, and the keepalives cannot save a
# link that is down for longer than they wait: the job then keeps running on
# the host, so a dropped follow reconnects and resumes from the bytes already
# received, and the result lines and exit status still arrive. Returns the
# job's exit status; 255 when the host stays unreachable for RECONNECT_SECS;
# JOB_LOST_RC when the job's wrapper on the host died without writing one.
# An INT, TERM or HUP here stops the job there (cancel_job); a dropped link
# does not.
JOB_LOST_RC=254

# A line every PING_SECS while this script lives; run_detached's follow reads
# them. It exits once this script is gone, however it went.
client_pings() {
    while kill -0 "$MAIN_PID" 2>/dev/null; do
        echo || return 0
        sleep "$PING_SECS"
    done
}

run_detached() {
    local copy="${TMPDIR:-/tmp}/test-host-follow.$$" got rc status down_since="" phase=follow line job
    # Built before the connection is written to: it runs commands.
    job=$(base64 | tr -d '\n')
    # The connection can drop at any moment after LOCKED. Unreaped, a write into
    # its pipe would end this script by SIGPIPE; reaped, its descriptors are
    # closed. SIGPIPE is held off and the write's error left unsaid: the read
    # below says whether the job started.
    trap '' PIPE
    { printf 'JOB %s\n' "$job" >&"$lock_out"; } 2>/dev/null || true
    trap - PIPE
    while :; do
        if ! IFS= read -r line 2>/dev/null <&"$lock_in"; then
            echo "✗ could not start the job on $HOST" >&2
            return 255
        fi
        [ "$line" = STARTED ] && break
        printf '%s\n' "$line"
    done
    trap 'cancel_job 2 "$copy"' INT
    trap 'cancel_job 15 "$copy"' TERM
    trap 'cancel_job 1 "$copy"' HUP
    : > "$LOG"
    : > "$copy"
    while :; do
        got=$(( $(wc -c < "$copy") ))
        rc=0
        if [ "$phase" = follow ]; then
            # Prints the log from byte $got on, and exits 0 once the job has
            # finished and every byte it wrote has been printed; 4 once its
            # wrapper is gone without a status. A follow stranded by a dropped
            # link prints nothing to fail on while the job is silent, so it
            # exits once the job's directory is collected. It runs in the
            # background so that a signal here is handled at once.
            # Its input is the script, then a ping every PING_SECS for as
            # long as this process lives (client_pings): bash reads a script
            # from a pipe a byte at a time, so the loop's read gets the pings.
            follow=$(cat <<FOLLOW
cd "$JOB_DIR" || exit 3
off=$got
while :; do
    [ -d "$JOB_DIR" ] || exit 3
    fin=0; [ ! -e rc ] || fin=1
    # A zombie counts as gone: a container's PID 1 may never reap it.
    alive=0; case "\$(ps -o stat= -p "\$(cat pid 2>/dev/null)" 2>/dev/null)" in ""|Z*) ;; *) alive=1 ;; esac
    size=\$(( \$( { wc -c < log; } 2>/dev/null || echo 0) ))
    if [ "\$size" -gt "\$off" ]; then tail -c +\$((off + 1)) log | head -c \$((size - off)); off=\$size; fi
    [ "\$fin" = 0 ] || exit 0
    if [ "\$alive" = 0 ] && [ ! -e rc ]; then sleep 1; [ -e rc ] || exit 4; fi
    # A ping is the run still following (the watchdog reads heartbeat); the
    # input closing is the run gone (client-gone), so nobody reads this.
    if IFS= read -r -t 1 _ping; then
        touch heartbeat
    elif [ \$? -le 128 ]; then
        date +%s > client-gone
        exit 5
    fi
done
FOLLOW
)
            (
                set +e
                ssh "${SSH_OPTS[@]}" "$HOST" bash -s < <({ printf '%s\n' "$follow"; client_pings; } 2>/dev/null) | tee -a "$copy" "$LOG"
                exit "${PIPESTATUS[0]}"
            ) &
            wait $! || rc=$?
            [ "$rc" -ne 0 ] || { phase=status; continue; }
        else
            # shellcheck disable=SC2087
            if status=$(ssh "${SSH_OPTS[@]}" "$HOST" bash -s <<STATUS
cat "$JOB_DIR/rc" && rm -rf "$JOB_DIR"
STATUS
            ); then
                trap - INT TERM HUP
                rm -f "$copy"
                return "$status"
            fi
            rc=255
        fi
        if [ "$rc" -eq 3 ] || [ "$rc" -eq 4 ]; then
            trap - INT TERM HUP
            rm -f "$copy"
            if [ "$rc" -eq 3 ]; then
                echo "✗ the job's directory $JOB_DIR is gone from $HOST" >&2
                return 255
            fi
            echo "✗ the job's wrapper on $HOST died without an exit status (killed, or the host restarted it)" >&2
            ssh "${SSH_OPTS[@]}" "$HOST" rm -rf "$JOB_DIR" 2>/dev/null || true
            return "$JOB_LOST_RC"
        fi
        if [ -z "$down_since" ] || [ "$(( $(wc -c < "$copy") ))" -gt "$got" ]; then down_since=$(date +%s); fi
        if [ $(( $(date +%s) - down_since )) -ge "$RECONNECT_SECS" ]; then
            trap - INT TERM HUP
            rm -f "$copy"
            echo "✗ $HOST unreachable for ${RECONNECT_SECS}s; the job may still be running there: $JOB_DIR/log" >&2
            return 255
        fi
        echo "→ lost the connection to $HOST (ssh exit $rc); the job keeps running there; reconnecting" >&2
        sleep "$RECONNECT_PAUSE_SECS"
    done
}

# Stops the job run_detached started, as a signal here asks: whatever runs in
# the container (helix_job_kill), then the wrapper's process group on the
# host, then its directory. An unreachable host leaves the job to its
# watchdog there, and says so.
cancel_job() { # <signal number> <follow copy>
    trap - INT TERM HUP
    echo "→ interrupted: stopping the job on $HOST" >&2
    # The container goes first, and the wrapper's group (which holds the job's
    # jobpool consumer) only once nothing is left there.
    # shellcheck disable=SC2016  # the snippet runs on the host
    { job_kill_snippet; cat <<'CANCEL'; } | ssh "${SSH_OPTS[@]}" "$HOST" bash -s -- "$JOB_DIR" "$CONTAINER" "$RUNDIR" "$JOB_TAG" "$KILL_GRACE_SECS" ||
job=$1 ctr=$2 dir=$3 tag=$4 grace=$5
helix_job_kill "$ctr" "$tag" "$dir" "$grace" || true
p=$(cat "$job/pid" 2>/dev/null) && { kill -TERM -- "-$p" 2>/dev/null || kill -TERM "$p" 2>/dev/null || true; }
rm -rf "$job"
CANCEL
        echo "✗ could not reach $HOST to stop the job; its watchdog there stops it within ${CLIENT_GRACE_SECS}s: $JOB_DIR" >&2
    rm -f "$2"
    exit $((128 + $1))
}

# Nanoseconds since the epoch. BSD date (a Mac) has no %N and prints it
# literally, which is not a number.
now_ns() {
    local t
    t=$(date +%s%N)
    case "$t" in
    *[!0-9]*) python3 -c 'import time; print(time.time_ns())' ;;
    *) echo "$t" ;;
    esac
}

# The default load ceiling for a host with <cpus> logical CPUs: four fifths of
# them, at least 1.
default_load_ceiling() { # <cpus>
    local c=$(( $1 * 4 / 5 ))
    echo $(( c > 0 ? c : 1 ))
}

# Prints the target of the host's jobpool when its daemon is running, nothing
# when there is none to join. The heredoc runs on the host, so JOBPOOL_BIN
# expands there.
host_pool_target() {
    local out
    # shellcheck disable=SC2087 # JOBPOOL_BIN is a local setting, expanded on the host.
    out=$(ssh "${SSH_OPTS[@]}" "$HOST" bash -se 2>/dev/null <<REMOTE
[ -x "$JOBPOOL_BIN" ] && "$JOBPOOL_BIN" status --json 2>/dev/null | sed -n 's/.*"running":true.*"target":\([0-9]*\).*/\1/p'
REMOTE
    ) || return 0
    if [ -n "$out" ]; then echo "$out"; fi
}

# Prints "<one-minute load, whole part> <ceiling>" for the test host, or nothing
# when either cannot be read.
host_load() {
    local out load ceiling
    # shellcheck disable=SC2087 # LOADAVG_FILE is a local setting, expanded here.
    out=$(ssh "${SSH_OPTS[@]}" "$HOST" bash -se 2>/dev/null <<REMOTE
cut -d" " -f1 "$LOADAVG_FILE"
nproc
REMOTE
    ) || return 0
    load=$(printf "%s\\n" "$out" | sed -n 1p)
    load=${load%%.*}
    ceiling=$MAX_LOAD
    if [ -z "$ceiling" ]; then
        ceiling=$(printf "%s\\n" "$out" | sed -n 2p)
        case "$ceiling" in "" | *[!0-9]*) return 0 ;; esac
        ceiling=$(default_load_ceiling "$ceiling")
    fi
    case "$load$ceiling" in "" | *[!0-9]*) return 0 ;; esac
    if [ -n "$load" ] && [ -n "$ceiling" ]; then echo "$load $ceiling"; fi
}

# Holds a run back while the host is over its ceiling, printing the reading at
# the start and every ten polls so a long wait still shows in the log.
wait_for_load() {
    [ "$MAX_LOAD" = 0 ] && return 0
    local reading load ceiling waited=0 polls=0 pool_target
    if [ -z "$MAX_LOAD" ]; then
        pool_target=$(host_pool_target)
        if [ -n "$pool_target" ]; then
            echo "→ jobpool running on $HOST (target $pool_target): it shares the CPUs among the builds, so this run does not wait for the load"
            return 0
        fi
    fi
    while :; do
        reading=$(host_load)
        [ -n "$reading" ] || return 0
        load=${reading% *}
        ceiling=${reading#* }
        [ "$load" -lt "$ceiling" ] && return 0
        if [ "$waited" -ge "$LOAD_WAIT_SECS" ]; then
            echo "✗ $HOST load $load is still over its ceiling of $ceiling after ${waited}s; not starting" >&2
            exit 1
        fi
        [ $((polls % 10)) -eq 0 ] &&
            echo "→ $HOST load $load, ceiling $ceiling; waiting for its one-minute load to fall under $ceiling (up to $((LOAD_WAIT_SECS / 60))m; HELIX_TEST_MAX_LOAD=N sets the ceiling, 0 never waits)" >&2
        sleep "$LOAD_POLL_SECS"
        waited=$((waited + LOAD_POLL_SECS))
        polls=$((polls + 1))
    done
}

probe() {
    if ! ssh "${SSH_OPTS[@]}" "$HOST" true 2>/dev/null; then
        echo "→ $HOST unreachable: sweep runs here"
        return 1
    fi
    local rtt
    rtt=$(ping -c 1 -W 1 "$HOST" 2>/dev/null | sed -n 's/.*time=\([0-9.]*\) ms.*/\1/p')
    if [ -n "$rtt" ] && awk -v r="$rtt" -v m="$PROBE_LAN_RTT_MS" 'BEGIN { exit !(r < m) }'; then
        echo "→ $HOST rtt $rtt ms, under ${PROBE_LAN_RTT_MS} ms: sweep runs on $HOST"
        return 0
    fi
    # Not on the LAN: price the sync this run would do against what the link
    # carries. A warm mirror sends a few KB; a cold one over a slow link does not pay.
    TREE=$(basename "$(git rev-parse --show-toplevel)")
    cd "$(git rev-parse --show-toplevel)"
    local list bytes rate t0 ns est
    list=$(mktemp); mirror_file_list > "$list"
    bytes=$(sync_files "$list" --dry-run --stats | sed -n 's/^Total transferred file size: \([0-9,]*\).*/\1/p' | tr -d ,)
    rm -f "$list"
    rate=${HELIX_TEST_PROBE_BYTES_PER_SEC:-}
    if [ -z "$rate" ]; then
        t0=$(now_ns)
        head -c "$PROBE_PAYLOAD_BYTES" /dev/urandom | ssh "${SSH_OPTS[@]}" "$HOST" 'cat > /dev/null'
        ns=$(( $(now_ns) - t0 ))
        rate=$(( PROBE_PAYLOAD_BYTES * 1000000000 / (ns > 0 ? ns : 1) ))
    fi
    est=$(( ${bytes:-0} / (rate > 0 ? rate : 1) ))
    if [ "$est" -lt "$PROBE_MAX_SYNC_SECS" ]; then
        echo "→ $HOST rtt ${rtt:-unknown} ms; ${bytes:-0} bytes at $rate B/s: estimated sync ${est}s, under ${PROBE_MAX_SYNC_SECS}s: sweep runs on $HOST"
        return 0
    fi
    echo "→ $HOST rtt ${rtt:-unknown} ms; ${bytes:-0} bytes at $rate B/s: estimated sync ${est}s, over ${PROBE_MAX_SYNC_SECS}s: sweep runs here"
    return 1
}

MODE=mirror
# --commit is a mode, not a make override, wherever it is written.
_args=()
for _a in "$@"; do if [ "$_a" = --commit ]; then MODE=commit; else _args+=("$_a"); fi; done
set -- ${_args[@]+"${_args[@]}"}
case "${1:-}" in ""|-h|--help) usage ;; esac
require_build_host HELIX_TEST_HOST || exit 2
HOST=$HELIX_TEST_HOST
case "${1:-}" in
    --prune)  case "${2:-14}" in *[!0-9]*) echo "✗ --prune takes a number of days" >&2; exit 2 ;; esac
              remove_mirrors "${2:-14}"; exit ;;
    --drop)   valid_tree_name "${2:-}" || { echo "✗ --drop needs a tree name (letters, digits, . _ -)" >&2; exit 2; }
              remove_mirrors - "$2"; exit ;;
    --probe)  probe; exit ;;
    -*)       usage ;;
esac

WHAT="${1:-}"
[ -n "$WHAT" ] || usage
shift

if [ "$WHAT" = mutate ] && [ "$MODE" = mirror ]; then
    echo "→ mutate reads git history, which a mirror does not carry: running the pushed commit in this tree's mutate checkout"
    MODE=commit
fi

SHA=$(git rev-parse HEAD)
SHORT=$(git rev-parse --short HEAD)
if [ "$MODE" = commit ]; then
    if ! git branch -r --contains "$SHA" 2>/dev/null | grep -q .; then
        echo "✗ $SHORT is not on any remote branch — push it first, or $HOST cannot fetch it" >&2
        exit 1
    fi
    if [ "$WHAT" = mutate ]; then
        # A checkout per tree, so one tree's mutate never queues behind another's.
        TREE=$(basename "$(git rev-parse --show-toplevel)")
        valid_tree_name "$TREE" || { echo "✗ tree directory '$TREE' is not a plain name (letters, digits, . _ -)" >&2; exit 2; }
        RUNDIR=$MUTATE/$TREE
        LOCK_FILE="$LOCK_PREFIX.mutate-$TREE.lock"
        LABEL="$TREE-$SHORT"
    else
        RUNDIR=$WORKDIR
        TREE=""
        LOCK_FILE="$COMMIT_LOCK_PREFIX-$(basename "$WORKDIR").lock"
        LABEL=$SHORT
    fi
    PROVENANCE="$SHA (pushed)"
else
    TOP=$(git rev-parse --show-toplevel)
    cd "$TOP"
    TREE=$(basename "$TOP")
    valid_tree_name "$TREE" || { echo "✗ tree directory '$TREE' is not a plain name (letters, digits, . _ -)" >&2; exit 2; }
    RUNDIR=$TREES/$TREE
    LOCK_FILE="$LOCK_PREFIX.tree-$TREE.lock"
    # Untracked files: the superproject's, and the edited submodule's (both are
    # mirrored). A file that vanishes before it is hashed is not an error.
    untracked() {
        git ls-files -z -o --exclude-standard
        [ ! -d "$EDITED_SUBMODULE" ] || git -C "$EDITED_SUBMODULE" ls-files -z -o --exclude-standard |
            while IFS= read -r -d '' f; do printf '%s/%s\0' "$EDITED_SUBMODULE" "$f"; done
    }
    UNTRACKED=$(untracked | tr -cd '\0' | wc -c)
    if git diff HEAD --quiet --ignore-submodules=dirty &&
       { [ ! -d "$EDITED_SUBMODULE" ] || git -C "$EDITED_SUBMODULE" diff HEAD --quiet; } &&
       [ "$UNTRACKED" -eq 0 ]; then
        LABEL="$TREE-$SHORT"
        PROVENANCE="HEAD $SHA + clean"
    else
        DIRTY=$( {
            git diff HEAD --binary --ignore-submodules=dirty
            [ ! -d "$EDITED_SUBMODULE" ] || git -C "$EDITED_SUBMODULE" diff HEAD --binary
            untracked | xargs -0 -r sha1sum 2>/dev/null || true
        } | sha1sum | cut -c1-10)
        LABEL="$TREE-$SHORT-dirty-$DIRTY"
        PROVENANCE="HEAD $SHA + dirty $DIRTY, $UNTRACKED untracked"
    fi
fi

# test-asan-one and test-tsan-one run the binary without -#, so a file tag matches nothing.
refuse_file_tag() {
    case "$2" in
        *'[#'*) echo "✗ $1 cannot filter by '$2': it passes no -#, so a [#file] tag matches no test. Name a tag from that file." >&2; exit 2 ;;
    esac
}

# $HELIX_J is resolved on the test host from the memory that is free when the job starts.
# $HELIX_JFLAG is -j$HELIX_J, or empty when the container joins the host's jobpool:
# make leaves an inherited jobserver when its command line has any -j.
# The job's name on the test host: the directory holding its script, log and
# status, and the HELIX_TEST_JOB every process of the job carries. It is known
# before the command is built, because a sanitizer job's report file is named
# after it.
JOB_TAG="$LOCK_PREFIX.job-$LABEL.$$"

# shellcheck disable=SC2016  # $HELIX_J must reach the host unexpanded
case "$WHAT" in
    # The mutate checkout is a standalone clone on a reflink filesystem, which
    # is what --workers needs; a later --workers in the caller's arguments wins.
    # A release branch's older mutate_diff.py has no --workers and would refuse
    # the whole run, so it is passed only where the checkout's script takes it.
    # Script hunks are judged by bats AND pytest, and the image has no pytest:
    # without the checkout's own venv (requirements.txt) every one of them is
    # NOT COVERED, however narrowly --shell-tests scopes them.
    mutate) CMD='{ [ -x .venv/bin/python3 ] && .venv/bin/python3 -c "import pytest" 2>/dev/null || make venv-setup >/dev/null; }; '"$YIELD_PRIORITY"'python3 scripts/mutate_diff.py --jobs $HELIX_J $(grep -qs -- --workers scripts/mutate_diff.py && echo --workers auto) '"$(printf '%q ' "$@")"
            YIELD=1 ;;
    asan)   _tag="${1:-}"; [ $# -gt 0 ] && shift
            refuse_file_tag asan "$_tag"
            # Trailing args become make overrides, so ASAN_RUN_OPTIONS can be
            # tuned per run (quarantine_size_mb keeps freed blocks poisoned, which
            # turns a recycled-memory SEGV into a heap-use-after-free report).
            # No tag is the nightly's own sharded run, leak ratchet included.
            # The job writes its report to a file of its own: two sanitizer jobs
            # at once in the container, one per tree, would read each other's
            # verdict from one shared file.
            SANITIZER_REPORT_FILE="/tmp/asan_output-$JOB_TAG.txt"
            if [ -z "$_tag" ]; then
                CMD='make test-asan $HELIX_JFLAG ASAN_REPORT_FILE='"$SANITIZER_REPORT_FILE"' '"$*"
            else
                CMD='make test-asan-one TEST="'"$_tag"'" $HELIX_JFLAG ASAN_REPORT_FILE='"$SANITIZER_REPORT_FILE"' '"$*"
            fi
            GB_PER_JOB=1.5 ;;
    tsan)   _tag="${1:-}"; [ $# -gt 0 ] && shift
            refuse_file_tag tsan "$_tag"
            # Same shape as asan: trailing args become make overrides, no tag is
            # the sharded full-suite run, and the report file is the job's own.
            SANITIZER_REPORT_FILE="/tmp/tsan_output-$JOB_TAG.txt"
            if [ -z "$_tag" ]; then
                CMD='make test-tsan $HELIX_JFLAG TSAN_REPORT_FILE='"$SANITIZER_REPORT_FILE"' '"$*"
            else
                CMD='make test-tsan-one TEST="'"$_tag"'" $HELIX_JFLAG TSAN_REPORT_FILE='"$SANITIZER_REPORT_FILE"' '"$*"
            fi
            TSAN_TAG="$_tag"
            GB_PER_JOB=1.5 ;;
    test)   CMD='make test $HELIX_JFLAG && ./build/bin/helix-tests'
            [ $# -eq 0 ] || CMD="$CMD $(printf '%q ' "$@")" ;;
    exec)   _build=0
            while [ $# -gt 0 ]; do
                case "$1" in
                    --build) _build=1; shift ;;
                    --) shift; break ;;
                    *) echo "✗ exec takes [--build] -- COMMAND [ARG...], not '$1'" >&2; exit 2 ;;
                esac
            done
            [ $# -gt 0 ] || { echo "✗ exec needs a command after --" >&2; exit 2; }
            case "${1##*/}" in
                bats)
                    echo "✗ bats does not run in the test container: it runs as root, its mirror has no .git," >&2
                    echo "  and it has neither GNU parallel nor shellcheck, so the shell suite fails there on" >&2
                    echo "  its environment. Run make test-shell locally, or on helix-dev (docker/Dockerfile.dev)." >&2
                    exit 2 ;;
            esac
            CMD=$(printf '%q ' "$@")
            [ "$_build" = 0 ] || CMD='make test $HELIX_JFLAG && '"$CMD" ;;
    # Trailing args become make overrides, e.g. SHARD_CONCURRENCY=24.
    # NPROCS pins the shard count (SWEEP_NPROCS); a trailing NPROCS= overrides it.
    # Failing shards' logs land in the mirror's build/, which outlives the
    # container's /tmp, so fetch_shard_artifacts can bring them back.
    sweep)  CMD="rm -rf $SHARD_ARTIFACTS && SHARD_ARTIFACT_ROOT=$SHARD_ARTIFACTS make unit-sweep NPROCS=$SWEEP_NPROCS"' $HELIX_JFLAG '"$*" ;;
    # land-gate's C++ lane: the CI-layout sweep and the [slow] tier side by side
    # over one build (mk/tests.mk gate-unit). Trailing args are make overrides,
    # each one argument however many spaces it holds.
    gate-unit)
            CMD="rm -rf $SHARD_ARTIFACTS && SHARD_ARTIFACT_ROOT=$SHARD_ARTIFACTS make --no-print-directory gate-unit"' $HELIX_JFLAG '"$([ $# -eq 0 ] || printf '%q ' "$@")" ;;
    asan-app|tsan-app)
        # RECIPE is the positional argument; --repeat N (default 25 in the
        # make target) widens the drive. Both map onto the make target's
        # RECIPE/REPEAT variables.
        _recipe=""; _repeat=""
        while [ $# -gt 0 ]; do
            case "$1" in
                --repeat)
                    [ $# -ge 2 ] || { echo "✗ --repeat needs a value" >&2; exit 2; }
                    _repeat="$2"; shift 2 ;;
                --recipe)
                    [ $# -ge 2 ] || { echo "✗ --recipe needs a value" >&2; exit 2; }
                    _recipe="$2"; shift 2 ;;
                *)
                    if [ -n "$_recipe" ]; then
                        echo "✗ unexpected argument '$1' (usage: $WHAT [RECIPE] --repeat N)" >&2
                        exit 2
                    fi
                    _recipe="$1"; shift ;;
            esac
        done
        _vars=""
        if [ -n "$_recipe" ]; then _vars="RECIPE=$_recipe"; fi
        if [ -n "$_repeat" ]; then _vars="$_vars REPEAT=$_repeat"; fi
        CMD="make $WHAT $_vars"' $HELIX_JFLAG'
        EXPECTED_REPEAT="${_repeat:-25}"
        GB_PER_JOB=1.5 ;;
    plugin-host)
        [ "$MODE" = mirror ] || { echo "✗ plugin-host runs the working tree; it takes no --commit" >&2; exit 2; }
        CMD="bash scripts/plugin-host-matrix.sh"
        [ $# -eq 0 ] || CMD="$CMD $(printf '%q ' "$@")" ;;
    runtime-cost)
        [ "$MODE" = mirror ] || { echo "✗ runtime-cost runs the working tree; it takes no --commit" >&2; exit 2; }
        CMD="python3 scripts/runtime_cost.py measure"
        [ $# -eq 0 ] || CMD="$CMD $(printf '%q ' "$@")" ;;
    *)      echo "✗ unknown job '$WHAT' (mutate | asan | tsan | test | exec | sweep | gate-unit | asan-app | tsan-app | plugin-host | runtime-cost)" >&2; exit 2 ;;
esac

# plugin-host and runtime-cost run on the host itself, and a yielding job is lowered further.
if [ "$GATE_PRIORITY" = 1 ] && [ "${HELIX_TEST_GATE:-0}" != 1 ] && [ "$YIELD" = 0 ] &&
    [ "$WHAT" != plugin-host ] && [ "$WHAT" != runtime-cost ]; then
    CMD="$DEFER_TO_GATES$CMD"
    echo "[$(date +%H:%M:%S)] test-host: running at nice 19 (non-gate run, so gates go first; HELIX_TEST_GATE_PRIORITY=0 to disable)"
fi

LOG="${TMPDIR:-/tmp}/test-host-$WHAT-$LABEL.log"
JOB_DIR="$LOCK_DIR/$JOB_TAG"                             # on the test host: the detached job's script, log and status

# The remote shell reads CMD inside single quotes; each ' in it (from a %q-quoted
# argument) closes and reopens them around an escaped quote.
CMD_SQ=${CMD//\'/\'\\\'\'}

# A failed mirror sweep keeps each failing shard's log (its last test case,
# its timeout output) on the test host; copy them here, where whoever reads
# the failure is. A hung shard otherwise names no test.
fetch_shard_artifacts() {
    case "$WHAT" in sweep | gate-unit) ;; *) return 0 ;; esac
    [ "$MODE" = mirror ] || return 0
    mkdir -p "$SHARD_ARTIFACTS" || return 0
    rsync -a -e "ssh ${SSH_OPTS[*]}" --rsync-path="$RSYNC_PATH" \
        "$HOST:$TREES_HOST/$TREE/$SHARD_ARTIFACTS/" "$SHARD_ARTIFACTS/" 2>/dev/null || return 0
    local d
    for d in "$SHARD_ARTIFACTS"/helix-shards-*; do
        [ -d "$d" ] && echo "→ failing shards' logs copied here: $d" >&2
    done
    return 0
}
echo "→ $HOST:$CONTAINER $RUNDIR @ $PROVENANCE, log $LOG"

wait_for_load

# One job per tree at a time: a second run would sync or reset files under the
# first one's build. The lock covers the sync too, so it is taken first.
take_lock "$LOCK_FILE" "$RUNDIR" "$WHAT $LABEL"

if [ "$MODE" = mirror ]; then
    LIST="${TMPDIR:-/tmp}/test-host-mirror-$TREE.$$"
    # shellcheck disable=SC2154  # _rc is assigned inside the trap string
    trap '_rc=$?; rm -f "$LIST"; [ "$_rc" -eq 0 ] || fetch_shard_artifacts' EXIT
    mirror_file_list > "$LIST"
    seed_mirror
    _t0=$(date +%s)
    prepare_mirror "$LIST"
    sync_files "$LIST"
    echo "→ synced $(tr -cd '\0' < "$LIST" | wc -c) files to $HOST:$TREES_HOST/$TREE in $(( $(date +%s) - _t0 ))s"
elif [ "$WHAT" = mutate ]; then
    seed_mutate_checkout || exit 1
fi

# The plugin matrix drives the host's docker from the mirror on the host, and
# writes its results outside the mirror, which the container owns.
if [ "$WHAT" = plugin-host ]; then
    PH_OUT="${HELIX_TEST_PLUGIN_HOST_OUT:-/tmp}/helix-plugin-host-$TREE"
    rc=0
    # shellcheck disable=SC2087  # the paths and the command resolve here
    run_detached <<REMOTE || rc=$?
set -euo pipefail
echo "→ $PROVENANCE"
rm -rf "$PH_OUT"
cd "$TREES_HOST/$TREE"
DOCKER="sudo -n docker" $CMD --out "$PH_OUT"
REMOTE
    _local_out="build/plugin-host/$(date +%Y%m%d-%H%M%S)"
    mkdir -p "$_local_out"
    rsync -a -e "ssh ${SSH_OPTS[*]}" "$HOST:$PH_OUT/" "$_local_out/" && echo "→ results in $_local_out"
    exit "$rc"
fi

# The measuring container sees /work as the shared one does. The run bounds itself,
# since a killed docker client leaves its container behind.
if [ "$WHAT" = runtime-cost ]; then
    # shellcheck disable=SC2087  # the paths and the command resolve here
    run_detached <<REMOTE
set -euo pipefail
echo "→ $PROVENANCE"
$(container_up)
image=\$(sudo -n docker inspect -f '{{.Image}}' "$CONTAINER")
sudo -n docker run --rm --init --volumes-from "$CONTAINER" -w "$RUNDIR" --memory 16g --memory-swap 16g \\
    --cap-add PERFMON --cap-add SYS_PTRACE "\$image" timeout -k 10 600 $CMD
REMOTE
    exit
fi

# The heredoc runs on the test host. docker needs sudo -n there (the ssh user
# need not be in the docker group), and git inside the container looks at a
# host-owned checkout, hence safe.directory. Every exec passes it in the
# environment (GIT_CONFIG_*), which reaches git under make and submodule too:
# concurrent runs share one container, and a `git config --global` write from
# each races on /root/.gitconfig.lock and fails one of them.
# shellcheck disable=SC2087  # client-side expansion is the point: the sha, the
# container name and the caller's arguments are resolved HERE, and the one value
# that has to stay server-side ($1 in D) is escaped.
run_detached <<REMOTE
set -euo pipefail
$(job_kill_snippet)
# However this script ends, nothing of the job stays running in the container.
# A signal is turned into an exit so the EXIT trap runs for it too.
trap 'helix_job_kill "$CONTAINER" "$JOB_TAG" "$RUNDIR" $KILL_GRACE_SECS || true' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
echo "→ $PROVENANCE"
# What a later tree's first run reads to pick the nearest mirror to seed from.
[ "$MODE" != mirror ] || printf '%s\n' "$SHA" | sudo -n tee "$TREES_HOST/$TREE/$HEAD_FILE" >/dev/null

# --- jobpool: join the host's machine pool when it is installed ---------
# The container sees the FIFO through whichever bind
# mount covers the pool's state dir; no such mount means no pool.
JP=$JOBPOOL_BIN
POOL_ENV=""
if [ ! -x "\$JP" ]; then
    :
elif ! _fifo=\$("\$JP" ensure 2>/dev/null); then
    echo "→ jobpool ensure failed on \$(hostname); sizing -j from memory"
else
    _state=\${_fifo%/fifo}
    while read -r _src _dst; do
        [ -n "\$_src" ] || continue
        case "\$_state/" in
            "\$_src"/*) POOL_ENV=\$("\$JP" container-env "\$_dst\${_state#"\$_src"}") && break ;;
        esac
    done <<< "\$(sudo -n docker inspect -f '{{range .Mounts}}{{.Source}} {{.Destination}}{{println}}{{end}}' "$CONTAINER" 2>/dev/null)"
    [ -n "\$POOL_ENV" ] || echo "→ jobpool state \$_state is not mounted in $CONTAINER; sizing -j from memory"
fi
# A background job beside a pool runs on idle cores with its own -j, and does
# not wait for the global lock either: pooled runs never take it.
if [ "$YIELD" = 1 ] && [ -n "\$POOL_ENV" ]; then
    POOL_ENV=""
    YIELD_UNPOOLED=1
    echo "→ background job: SCHED_IDLE, outside the jobpool, so pooled runs keep every token and core they want"
else
    YIELD_UNPOOLED=0
fi
# Tells the watchdog to hold a pool consumer for the job's whole life.
[ -z "\$POOL_ENV" ] || echo "\$JP" > "$JOB_DIR/pooled"

# Without a pool, -j comes from MemAvailable at start, which only holds while
# this is the only run allocating: runs of different trees take turns then.
if [ -z "\$POOL_ENV" ] && [ "\$YIELD_UNPOOLED" = 0 ]; then
    exec 8>>"$LOCK_DIR/$LOCK_PREFIX.global.lock"
    if ! flock -n 8; then
        echo "→ no jobpool on \$(hostname): waiting for the run ahead, since -j is sized for one"
        flock 8
    fi
fi

# --- ZFS: headroom check, and heal a zfs_arc_max cap left behind ------------
# A marker "<pid> <bytes>" records a zfs_arc_max cap that a test-host-run set and did
# not undo. Once its pid is gone, the recorded bytes go back and the marker goes.
# 0 or garbage is not a value to write, so that marker stays and is named.
ARC_PARAM=${HELIX_TEST_ARC_PARAM:-/sys/module/zfs/parameters/zfs_arc_max}
ARC_SYS_FREE=${HELIX_TEST_ARC_SYS_FREE:-/sys/module/zfs/parameters/zfs_arc_sys_free}
ARC_MARK=${HELIX_TEST_ARC_MARK:-/tmp/.helix-test-host-arc-orig}
if [ -e "\$ARC_MARK" ]; then
    read -r _mpid _orig < "\$ARC_MARK" || true
    if [ -n "\${_mpid:-}" ] && kill -0 "\$_mpid" 2>/dev/null; then
        :   # its run is still live and restores the value itself
    elif [ "\${_orig:-0}" -gt 0 ] 2>/dev/null && sudo -n sh -c "echo \$_orig > \$ARC_PARAM" 2>/dev/null; then
        sudo -n rm -f "\$ARC_MARK" 2>/dev/null || true
        echo "→ restored zfs_arc_max to \$_orig from leftover cap marker \$ARC_MARK"
    else
        echo "✗ leftover cap marker \$ARC_MARK ('\$(cat "\$ARC_MARK" 2>/dev/null)') holds no bytes to restore; check zfs_arc_max by hand, then delete it" >&2
    fi
fi
if _sf=\$(cat "\$ARC_SYS_FREE" 2>/dev/null) && [ "\${_sf:-0}" -lt $((SYS_FREE_FLOOR_GB << 30)) ] 2>/dev/null; then
    echo "⚠ zfs_arc_sys_free is \$_sf bytes, under ${SYS_FREE_FLOOR_GB} GiB: a burst of compilers can outrun ARC reclaim (see the test-host-run.sh header)" >&2
fi

# The container has no restart policy, so a NAS reboot leaves it stopped and
# docker exec fails several steps before anything explains why.
$(container_up)

# Derive the job count from what is free NOW, bounded by cores. The container
# answers, so a memory limit on it bounds -j: the host's MemAvailable alone
# would size past the limit and the kernel would kill compilers inside it.
_avail_kb=\$($(container_mem_cmd) 2>/dev/null)
case "\$_avail_kb" in '' | *[!0-9]*) _avail_kb=\$(awk '/^MemAvailable/{print \$2}' /proc/meminfo) ;; esac
HELIX_J=\$(awk -v per=$GB_PER_JOB -v cpus="\$(nproc)" -v kb="\$_avail_kb" '
    BEGIN { j = int((kb/1048576) / per); if (j > cpus) j = cpus; if (j < 4) j = 4; print j }')
# A background job outside the pool and the lock sized its -j from the same
# free memory a gate or a second background job may be sizing from now, so it
# takes half.
if [ "\$YIELD_UNPOOLED" = 1 ]; then
    _full_j=\$HELIX_J
    HELIX_J=\$(( _full_j / 2 > 1 ? _full_j / 2 : 1 ))
    echo "→ background job: half of the -j\$_full_j free memory allows"
fi
if [ -n "\$POOL_ENV" ]; then
    HELIX_JFLAG=""
    echo "→ \$(( _avail_kb / 1048576 ))GB available to $CONTAINER, joining jobpool: \$("\$JP" status --json 2>/dev/null | sed -n 's/.*"target":\([0-9]*\).*/target \1/p')"
else
    HELIX_JFLAG="-j\$HELIX_J"
    echo "→ \$(( _avail_kb / 1048576 ))GB available to $CONTAINER, using -j\$HELIX_J"
fi

D() { sudo -n docker exec -w "$RUNDIR" $GIT_SAFE_ENV -e HELIX_TEST_JOB="$JOB_TAG" -e CCACHE_DIR="$CCACHE" -e HELIX_J="\$HELIX_J" -e HELIX_JFLAG="\$HELIX_JFLAG" "$CONTAINER" bash -lc "\$1"; }

$(ccache_shared "$RUNDIR")

# Before git touches the --commit checkout. A mirror run waited before its sync;
# this second wait costs one docker exec.
$(orphan_wait)

if [ "$MODE" = commit ]; then
    # Submodules are fetched by the update below, for $SHA's pins only. Recursing
    # here fetches the pin of every new superproject commit, and one pin to a
    # submodule commit that was rebased away before pushing fails the whole fetch.
    D 'git fetch --quiet --all --recurse-submodules=no'
    # mutate_diff.py's default base is the nearest fork point among origin/main and the
    # local main. A local main left behind by an earlier job puts that fork point
    # before everything since, so the run is handed foreign hunks and refuses. Bring
    # it level with the remote before the reset below.
    D 'git fetch --quiet origin main && git update-ref refs/heads/main FETCH_HEAD'
    # A copied checkout's index holds the source's inode and ctime for every
    # file. Refreshed first, git compares content and rewrites only what
    # differs; unrefreshed, the reset rewrites every file and make rebuilds all.
    D 'git update-index -q --refresh >/dev/null; git submodule foreach --quiet --recursive "git update-index -q --refresh >/dev/null; true"'
    # The submodules carry the patches of the commit the last job built, and
    # `git submodule update` refuses to overwrite them when the new pin moves a
    # patched file. Undo them twice: with the old commit's rules, which name its
    # own set, and with the new commit's, which also read the drift stamp; a
    # checkout of a commit older than the stamp-reading reset needs the first.
    # A checkout copied from a tree on another line can still hold submodule
    # edits that neither set names (another LVGL version's patches, say), which
    # would stop the update moving a pin or survive it; --force discards them,
    # and reapply-patches below restores this commit's own.
    D 'make reset-patches >/dev/null 2>&1 || true'
    D 'git reset --hard --quiet $SHA && make reset-patches >/dev/null && git submodule update --init --recursive --force --quiet'
    # A submodule already at its pin keeps the patches an earlier job applied, so a
    # commit that edits a patch in patches/ meets the old revision and the build's
    # drift check refuses. Reapply against this commit's patches/ every run.
    D 'make reapply-patches >/dev/null'
    D 'git log --oneline -1'
fi
if [ -n "\$POOL_ENV" ]; then
    # jobpool exec on the host keeps the pool's consumer live for the whole
    # build; inside, the container opens the FIFO and exports MAKEFLAGS. The
    # FIFO is mode 600, so a container uid that is not root (or is a remapped
    # root) cannot open it; that run takes its own -j instead.
    "\$JP" exec -- sudo -n docker exec -w "$RUNDIR" $GIT_SAFE_ENV -e HELIX_TEST_JOB="$JOB_TAG" -e CCACHE_DIR="$CCACHE" -e HELIX_J="\$HELIX_J" -e HELIX_JFLAG= "$CONTAINER" bash -lc \
        "if { \$POOL_ENV; } 2>/dev/null; then :; else "'echo "→ uid \$(id -u) cannot open the jobpool FIFO; using -j\$HELIX_J"; HELIX_JFLAG=-j\$HELIX_J; fi; $CMD_SQ 2>&1'
else
    D '$CMD_SQ 2>&1'
fi
REMOTE

# A sanitizer job writes its report to a file of its own in the container, the
# one its make command names: with one file for every job, two jobs at once
# there read each other's verdict. Bring the report beside the job's log, and
# drop the container's copy so reports do not pile up in its /tmp. A job that
# never reached its run leaves none, and that is left to the checks below.
if [ -n "${SANITIZER_REPORT_FILE:-}" ]; then
    REPORT_LOCAL="${LOG%.log}.reports.txt"
    # shellcheck disable=SC2087  # the container and the report path resolve here
    ssh "${SSH_OPTS[@]}" "$HOST" bash -s > "$REPORT_LOCAL" 2>/dev/null <<REMOTE || true
sudo -n docker exec $CONTAINER cat $SANITIZER_REPORT_FILE 2>/dev/null
sudo -n docker exec $CONTAINER rm -f $SANITIZER_REPORT_FILE
REMOTE
    if [ -s "$REPORT_LOCAL" ]; then
        echo "→ sanitizer report: $REPORT_LOCAL"
    else
        rm -f "$REPORT_LOCAL"
    fi
fi

# A sanitizer run that produced no Catch2 summary ran nothing, whatever its exit
# code said. Refusing to call that a pass is the whole point of checking.
if [ "$WHAT" = asan ] && ! grep -qE 'All tests passed|test cases:|assertions:' "$LOG"; then
    echo ""
    echo "✗ no Catch2 summary in $LOG — the suite did not run, so this is not a clean ASAN result" >&2
    exit 1
fi
# A tagged TSan run tees the binary's own output, so it must carry a Catch2
# summary. The sharded full run keeps shard logs to itself and prints only the
# verdict, so that is what it must carry.
if [ "$WHAT" = tsan ]; then
    if [ -n "${TSAN_TAG:-}" ]; then _want='All tests passed|test cases:|assertions:'
    else _want='TSAN clean'; fi
    if ! grep -qE "$_want" "$LOG"; then
        echo ""
        echo "✗ no '$_want' in $LOG — the suite did not run, so this is not a clean TSAN result" >&2
        exit 1
    fi
fi

# mutate_diff.py ends every run it completes with a verdict: VERDICT: on main, the
# hunk tally or FAIL: on a release branch. A run that refused its arguments or never
# started prints none, and can still exit 0.
if [ "$WHAT" = mutate ] && ! grep -qE '^VERDICT: |^FAIL: |^[0-9]+ hunk\(s\): ' "$LOG"; then
    echo ""
    echo "✗ no mutation verdict in $LOG — mutate_diff.py did not run to the end" >&2
    exit 1
fi

# An app run has no Catch2 summary to check; its evidence is the verdict line
# the make target prints and the per-pass lines the drive prints. The remote
# make already enforces both; this re-checks the local log so an exit 0 that
# somehow carried no verdict cannot be read as clean either.
if [ "$WHAT" = asan-app ] || [ "$WHAT" = tsan-app ]; then
    if ! grep -q 'clean — no sanitizer reports' "$LOG"; then
        echo ""
        echo "✗ no clean-verdict line in $LOG — the sanitizer verdict never ran" >&2
        exit 1
    fi
    passes=$(grep -cE '^\[screenshot\] recipe pass [0-9]+/[0-9]+' "$LOG" || true)
    if [ "$passes" -ne "$EXPECTED_REPEAT" ]; then
        echo ""
        echo "✗ expected $EXPECTED_REPEAT recipe passes in $LOG, found $passes — the drive did not complete" >&2
        exit 1
    fi
fi
