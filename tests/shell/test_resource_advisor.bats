#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/resource-advisor.sh runs as a PreToolUse hook on every Bash call. It
# never blocks: it answers with a suggestion, or with nothing. The share and the
# memory figure come from `helix-claim jobs -v`, stubbed here through
# HELIX_ADVISOR_JOBS_CMD so each case controls how busy the box looks.

load helpers

ADVISOR="scripts/resource-advisor.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    TEST_DIR="$(mktemp -d)"
    export HELIX_ADVISOR_JOBS_CMD="$TEST_DIR/jobs"
    export JOBS_CALLED="$TEST_DIR/jobs.called"
    HELIX_ADVISOR_HOSTS=$(hostname -s)
    export HELIX_ADVISOR_HOSTS
    roomy
}

teardown() {
    rm -rf "$TEST_DIR"
}

# A `helix-claim jobs -v` stand-in: the -v line on stderr, the share on stdout.
stub_jobs() {
    local share="$1" avail="$2" extra="${3:-}"
    cat > "$HELIX_ADVISOR_JOBS_CMD" <<EOF
#!/usr/bin/env bash
touch "$JOBS_CALLED"
echo "ncpu=32 availGB=$avail -> -j$share$extra" >&2
echo "$share"
EOF
    chmod +x "$HELIX_ADVISOR_JOBS_CMD"
}
roomy() { stub_jobs 16 60; }
narrow_share() { stub_jobs 6 60; }
tight_memory() { stub_jobs 16 12; }

advise() {
    local json
    json=$(jq -cn --arg c "$1" '{tool_name: "Bash", tool_input: {command: $c}}')
    run bash -c "printf '%s' \"\$1\" | $ADVISOR" _ "$json"
}

context() {
    printf '%s' "$output" | jq -r '.hookSpecificOutput.additionalContext'
}

# Silence and speed on ordinary commands

@test "an ordinary command gets no output and never reads the box" {
    advise "git status --short"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
    [ ! -e "$JOBS_CALLED" ]
}

# Always on the test host, however quiet thelio is

# A test-host-run.sh stand-in offering exactly the modes named.
host_modes() {
    { printf '#!/usr/bin/env bash\ncase "$1" in\n'
      for m in "$@"; do printf '    %s)\n        ;;\n' "$m"; done
      printf 'esac\n'; } > "$TEST_DIR/test-host-run.sh"
    export HELIX_ADVISOR_TEST_HOST_RUN="$TEST_DIR/test-host-run.sh"
}

@test "a mutation run is sent to the test host" {
    advise "make mutate-diff"
    contains "test-host-run.sh mutate" "$(context)"
}

# Only when thelio is tight

@test "a docker cross build is sent to the test host only when thelio is tight" {
    advise "make snapmaker-u1-docker"
    [ -z "$output" ]
    tight_memory
    advise "make snapmaker-u1-docker"
    contains "test host" "$(context)"
    contains "scripts/helix-claim resources" "$(context)"
}

# Contract with Claude Code and with helix-claim

@test "garbage on stdin exits 0 with no output" {
    run bash -c "printf 'not json' | $ADVISOR"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
    # Past the fast path, so jq itself sees the broken input.
    run bash -c "printf 'mutate-diff {' | $ADVISOR"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "a hung helix-claim is cut off and fails open" {
    printf '#!/usr/bin/env bash\nsleep 30\n' > "$HELIX_ADVISOR_JOBS_CMD"
    local start=$SECONDS
    advise "make -j40 x"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
    [ $((SECONDS - start)) -lt 6 ] || fail "took $((SECONDS - start))s"
}

# Boundaries

# Mentions are not invocations

@test "a commit message naming heavy commands is silent" {
    tight_memory
    advise 'git commit -m x -m "mutation: make mutate-diff reverted it; make full-test-run green; gdb on helix-tests"'
    [ -z "$output" ]
}

# Spellings of the real offenders

# With a jobpool: the make shim strips -j, and tightness is the pool's free tokens

stub_pool() {
    local target="$1" free="$2" avail="$3"
    cat > "$HELIX_ADVISOR_JOBS_CMD" <<EOF
#!/usr/bin/env bash
touch "$JOBS_CALLED"
echo "pool target=$target available=$free availGB=$avail -> -j$target" >&2
echo "$target"
EOF
    chmod +x "$HELIX_ADVISOR_JOBS_CMD"
}

# `helix-claim jobs` is make's -j, never a size for other runners

