#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `take worktree:<main tree>` refuses while the latest completed main-CI run on
# origin/main failed, so nobody starts editing on top of a red main without
# knowing. --ack-red-main overrides it. Other trees are unaffected, and an
# unreadable CI state (no gh, gh failing) lets the take proceed with a warning.
# gh is always a mock here; the real one is never called.

load helpers

CLAIM="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim"

setup() {
    export HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    MAIN="$BATS_TEST_TMPDIR/mainrepo"
    LINKED="$MAIN/.worktrees/feat"
    mkdir -p "$MAIN" "$BATS_TEST_TMPDIR/bin"
    cd "$MAIN" || return 1
    git init -q -b main .
    git config user.email t@example.com
    git config user.name tester
    echo a > f.txt; git add f.txt; git commit -qm base --no-verify
    git remote add origin https://example.invalid/x.git
    git worktree add -q -b feat "$LINKED"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
    GH_ARGS="$BATS_TEST_TMPDIR/gh.args"
    sleep 120 & OWNER=$!
}

teardown() {
    [ -n "${OWNER:-}" ] && kill "$OWNER" 2>/dev/null
    return 0
}

# Newest first, as gh prints them: workflow<TAB>conclusion<TAB>sha[<TAB>run id].
# `gh run view` answers with the conclusion of each job the file GH_JOBS names
# holds (one {"name":...,"conclusion":...} a line) that the query selects, and
# exits GH_VIEW_RC.
mock_gh_runs() {
    printf '%s\n' "$@" > "$BATS_TEST_TMPDIR/gh.out"
    cat > "$BATS_TEST_TMPDIR/bin/gh" <<MOCK
#!/bin/sh
echo "\$*" >> "$GH_ARGS"
case "\$1 \$2" in
    "run view")
        if [ -n "\${GH_JOBS:-}" ]; then
            want=\$(printf '%s\n' "\$*" | sed -n 's/.*\.name=="\([^"]*\)".*/\1/p')
            sed -n 's/^.*"name": *"\([^"]*\)", *"conclusion": *"\([^"]*\)".*$/\1\t\2/p' "\$GH_JOBS" \
                | awk -F'\t' -v w="\$want" '\$1 == w { print \$2 }'
        fi
        exit "\${GH_VIEW_RC:-0}" ;;
esac
cat "$BATS_TEST_TMPDIR/gh.out"
MOCK
    chmod +x "$BATS_TEST_TMPDIR/bin/gh"
}

TAB=$'\t'

@test "take worktree:main is refused while the latest Build run on main failed" {
    mock_gh_runs "Build${TAB}failure${TAB}abc123456" "Build${TAB}success${TAB}old000000"
    run "$CLAIM" take worktree:main edit --pid "$OWNER"
    [ "$status" -eq 1 ]
    contains "REFUSED" "$output"
    contains "origin/main is red" "$output"
    contains "Build abc123456" "$output"
    contains "--ack-red-main" "$output"
    contains "--branch main" "$(cat "$GH_ARGS")"
}

@test "--ack-red-main takes the claim anyway" {
    mock_gh_runs "Build${TAB}failure${TAB}abc123456"
    run "$CLAIM" take worktree:main edit --pid "$OWNER" --ack-red-main
    [ "$status" -eq 0 ]
    contains "CLAIMED" "$output"
}

@test "a green latest run lets the take through even after an older failure" {
    mock_gh_runs "Build${TAB}success${TAB}new000000" "Build${TAB}failure${TAB}old000000"
    run "$CLAIM" take worktree:main edit --pid "$OWNER"
    [ "$status" -eq 0 ]
}

# Build's run fails when its macOS job does, while its Build Status job, the one
# the branch requires, stands on the Linux jobs alone. The run's own conclusion
# says less than that job.
@test "a Build run is judged by its Build Status job: a cancelled macOS job alone is not red" {
    mock_gh_runs "Build${TAB}failure${TAB}abc123456${TAB}1111"
    printf '{"name":"build-macos","conclusion":"cancelled"}\n{"name":"Build Status","conclusion":"success"}\n' \
        > "$BATS_TEST_TMPDIR/gh.jobs"
    GH_JOBS="$BATS_TEST_TMPDIR/gh.jobs" run "$CLAIM" take worktree:main edit --pid "$OWNER"
    [ "$status" -eq 0 ]
    contains "CLAIMED" "$output"
    contains "run view 1111 --json jobs" "$(cat "$GH_ARGS")"
    lacks "skipping the red-main check" "$output"
}

@test "a gh that fails lets the take proceed with a one-line warning" {
    printf '#!/bin/sh\nexit 1\n' > "$BATS_TEST_TMPDIR/bin/gh"; chmod +x "$BATS_TEST_TMPDIR/bin/gh"
    run "$CLAIM" take worktree:main edit --pid "$OWNER"
    [ "$status" -eq 0 ]
    contains "skipping the red-main check" "$output"
    contains "CLAIMED" "$output"
}

