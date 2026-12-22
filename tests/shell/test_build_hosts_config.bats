#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The build-hosts file (scripts/lib/build_hosts.sh): one parser, which the
# scripts source and make asks through $(shell). The file names the hosts, the
# environment beats the file on both sides, a line the parser cannot take is
# named and skipped, and a make that uses no remote host never runs the parser,
# so a broken file cannot break an ordinary build.

ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LIB="$ROOT/scripts/lib/build_hosts.sh"

setup() {
    load helpers
    cd "$(scratch_tree)" || return 1
    mock_command_script ssh 'touch "$BATS_TEST_TMPDIR/ssh-called"; exit 255'
    # A makefile that prints what a recipe under mk/remote.mk sees.
    SHOW="$BATS_TEST_TMPDIR/show.mk"
    cat > "$SHOW" <<'MK'
show-remote:
	@echo 'host=[$(REMOTE_HOST)] dir=[$(REMOTE_DIR)] user=[$(REMOTE_USER)]'
show-env:
	@echo "env-test-host=[$$HELIX_TEST_HOST] env-build-dir=[$$REMOTE_BUILD_DIR]"
MK
}

hosts() { printf '%s\n' "$@" > "$HELIX_BUILD_HOSTS_FILE"; }
via_make() { run make -s -f mk/remote.mk -f "$SHOW" "$@"; }
via_shell() { run bash -c '. "$1"; echo "host=[${REMOTE_HOST:-}] dir=[${REMOTE_DIR:-}] user=[${REMOTE_USER:-}]"' _ "$LIB"; }

@test "make and the shell read the same values from the file" {
    hosts REMOTE_HOST=fromfile.invalid REMOTE_DIR=/srv/fromfile
    via_make show-remote
    [ "$status" -eq 0 ]
    contains "host=[fromfile.invalid] dir=[/srv/fromfile]" "$output"
    via_shell
    contains "host=[fromfile.invalid] dir=[/srv/fromfile]" "$output"
}

@test "the environment beats the file, through make and in the shell" {
    hosts REMOTE_HOST=fromfile.invalid REMOTE_DIR=/srv/fromfile
    REMOTE_HOST=fromenv.invalid via_make show-remote
    contains "host=[fromenv.invalid] dir=[/srv/fromfile]" "$output"
    REMOTE_HOST=fromenv.invalid via_shell
    contains "host=[fromenv.invalid] dir=[/srv/fromfile]" "$output"
    # The make command line beats both.
    REMOTE_HOST=fromenv.invalid via_make show-remote REMOTE_HOST=cmdline.invalid
    contains "host=[cmdline.invalid]" "$output"
}

@test "a line the parser cannot take is named and skipped; the good lines still apply" {
    hosts 'HELIX_TEST_HOST zeus' 'REMOTE_HOST=good.invalid' 'export REMOTE_USER=x' '  REMOTE_DIR=/indented'
    via_shell
    contains "host=[good.invalid] dir=[] user=[]" "$output"
    contains ":1: not KEY=VALUE" "$output"
    contains ":3: not KEY=VALUE" "$output"
    contains ":4: not KEY=VALUE" "$output"
    via_make show-remote
    contains "host=[good.invalid] dir=[] user=[]" "$output"
}

# An ssh that saves what each call reads on stdin (the remote scripts
# remote-build.sh sends) and succeeds without reaching anything.
capture_ssh() {
    mock_command_script ssh 'n=$(ls "$BATS_TEST_TMPDIR"/ssh-in-* 2>/dev/null | wc -l | tr -d " ")
case " $* " in *" -O "*) exit 0 ;; esac
cat > "$BATS_TEST_TMPDIR/ssh-in-$n"; exit 0'
    mock_command_script scp 'exit 0'
}

# A history of the test's own for remote-build.sh to read: a bare origin with
# one commit on main and a second only under a pull request's ref, as a PR's
# head is on the server. <dir>/pr is a checkout of that head one commit deep,
# which is what a CI run of a pull request holds. Prints both commits.
remote_build_history() { # <dir>
    local d=$1
    git init -q --bare -b main "$d/origin.git"
    git init -q -b main "$d/work"
    git -C "$d/work" config user.email t@example.com
    git -C "$d/work" config user.name tester
    git -C "$d/work" remote add origin "$d/origin.git"
    echo a > "$d/work/a.txt"
    git -C "$d/work" add a.txt
    git -C "$d/work" commit -qm a
    git -C "$d/work" push -q origin main
    echo b > "$d/work/b.txt"
    git -C "$d/work" add b.txt
    git -C "$d/work" commit -qm b
    git -C "$d/work" push -q origin HEAD:refs/pull/1/head
    git init -q "$d/pr"
    git -C "$d/pr" remote add origin "$d/origin.git"
    git -C "$d/pr" fetch -q --depth 1 origin refs/pull/1/head
    git -C "$d/pr" switch -q --detach FETCH_HEAD
    git -C "$d/work" rev-parse HEAD~1 HEAD
}

# The build script remote-build.sh sent resets the remote clone to <sha>.
resets_to() { # <sha>
    [ -n "$1" ] || fail "resets_to needs the commit the remote resets to"
    local build
    build=$(grep -l "JOBS_ARG=" "$BATS_TEST_TMPDIR"/ssh-in-*)
    [ -n "$build" ] || fail "no build script captured: $(ls "$BATS_TEST_TMPDIR")"
    grep -qF "git reset --quiet --hard $1" "$build"
}

# Everything after the newest commit origin has travels as one patch, and the
# remote resets its clone to that commit first. It is the parent of the oldest
# commit origin lacks; one commit deep there is no parent to name, and the
# commit itself is the base: the remote says whether origin has it.
@test "remote-build.sh bases its patch on the parent of the first commit origin lacks, or on that commit when the checkout has no parent" {
    capture_ssh
    hosts REMOTE_HOST=ok.invalid
    local d="$BATS_TEST_TMPDIR/history" a b
    read -r a b <<<"$(remote_build_history "$d" | tr '\n' ' ')"
    [ -n "$a" ] && [ -n "$b" ] || fail "history gave: a=[$a] b=[$b]"

    git clone -q "$d/origin.git" "$d/full"
    git -C "$d/full" fetch -q origin refs/pull/1/head
    git -C "$d/full" switch -q --detach FETCH_HEAD
    cd "$d/full"
    run "$ROOT/scripts/remote-build.sh" test
    [ "$status" -eq 0 ] || fail "remote-build failed: $output"
    resets_to "$a"

    rm -f "$BATS_TEST_TMPDIR"/ssh-in-*
    cd "$d/pr"
    run "$ROOT/scripts/remote-build.sh" test
    [ "$status" -eq 0 ] || fail "remote-build failed: $output"
    resets_to "$b"
}

@test "a remote make target with no host refuses in one line, naming the file" {
    run make -s -f mk/remote.mk remote-ssh
    [ "$status" -ne 0 ]
    [ "${#lines[@]}" -eq 1 ]
    contains "REMOTE_HOST is not set" "$output"
    contains "$HELIX_BUILD_HOSTS_FILE" "$output"
    # The rsync targets need the directory too: --delete into "host:/" is what
    # an empty one would mean.
    REMOTE_HOST=h.invalid run make -s -f mk/remote.mk remote-sync
    [ "$status" -ne 0 ]
    contains "REMOTE_DIR is not set" "$output"
    [ ! -e "$BATS_TEST_TMPDIR/ssh-called" ]
}

# An ssh that logs each target it is asked for, then answers as the host's
# name says: up.* answers, hang.* never returns, anything else is a name the
# resolver cannot look up.
mock_candidate_ssh() {
    mock_command_script ssh 'for a; do [ "$a" = true ] && break; h=$a; done
echo "$h" >> "$BATS_TEST_TMPDIR/ssh-log"
case "$h" in
    *up.*) exit 0 ;;
    *hang.*) exec sleep 30 ;;
    *) echo "ssh: Could not resolve hostname $h: nodename nor servname provided, or not known" >&2; exit 255 ;;
esac'
}
resolve() { run bash -c '. "$1"; resolve_build_host "$2"; rc=$?; echo "value=[${!2}]"; exit $rc' _ "$LIB" "$@"; }

@test "a candidate list resolves to the first host that answers, and names the pick" {
    mock_candidate_ssh
    hosts HELIX_TEST_HOST=dead.invalid,up.invalid,up2.invalid
    resolve HELIX_TEST_HOST
    [ "$status" -eq 0 ]
    contains "value=[up.invalid]" "$output"
    contains "→ HELIX_TEST_HOST=up.invalid (not answering: dead.invalid: no such name)" "$output"
    [ "$(cat "$BATS_TEST_TMPDIR/ssh-log")" = "$(printf 'dead.invalid\nup.invalid')" ]
}

@test "a candidate that hangs is killed at the limit and the next one is tried" {
    mock_candidate_ssh
    start=$(date +%s)
    HELIX_HOST_PROBE_SECS=1 REMOTE_HOST=hang.invalid,up.invalid resolve REMOTE_HOST
    [ "$status" -eq 0 ]
    [ $(( $(date +%s) - start )) -le 4 ]
    contains "value=[up.invalid]" "$output"
    contains "hang.invalid: timeout after 1s" "$output"
}

@test "no candidate answering fails naming every one tried, with what to try" {
    mock_candidate_ssh
    HELIX_HOST_PROBE_SECS=1 HELIX_TEST_HOST=dead.invalid,hang.invalid resolve HELIX_TEST_HOST
    [ "$status" -ne 0 ]
    contains "✗ HELIX_TEST_HOST: no candidate answered ssh (tried dead.invalid: no such name; hang.invalid: timeout after 1s)" "$output"
    # require_build_host refuses the same way scripts expect of a missing host.
    HELIX_HOST_PROBE_SECS=1 HELIX_TEST_HOST=dead.invalid run bash -c '. "$1"; HELIX_TEST_HOST=dead.invalid,dead2.invalid; require_build_host HELIX_TEST_HOST' _ "$LIB"
    [ "$status" -eq 2 ]
    contains "no candidate answered" "$output"
    contains "HELIX_HOST_PROBE_SECS=30" "$output"
}

