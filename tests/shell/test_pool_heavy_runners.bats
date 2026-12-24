#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Everything heavy shares the jobpool's one budget: the bats suite follows a
# growing hold's slot file, container builds size themselves from
# JOBPOOL_SLOTS (`helix-claim hold`, scripts/pool-docker.sh), and a

bats_require_minimum_version 1.5.0
load helpers

REPO="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
POOL_DOCKER="$REPO/scripts/pool-docker.sh"

setup() {
    # The suite itself runs under a hold; nothing here may inherit it.
    unset JOBPOOL JOBPOOL_SLOTS MAKEFLAGS MFLAGS MAKELEVEL HELIX_JOBS_FILE
    export HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    FAKE="$BATS_TEST_TMPDIR/fake-jobpool"
    export FAKE_LOG="$BATS_TEST_TMPDIR/fake-jobpool.log"
    BIN="$BATS_TEST_TMPDIR/bin"
    mkdir -p "$BIN"
    export HELIX_NINJA_CACHE="$BATS_TEST_TMPDIR/ninja-cache"
    export HELIX_NINJA_URL="file://$BATS_TEST_TMPDIR/no-such-ninja.zip"
    # A docker that prints its argv one per line, then the env it was given.
    cat > "$BIN/docker" <<'EOF'
#!/bin/sh
printf '%s\n' "$@"
echo "ENV JOBPOOL_SLOTS=${JOBPOOL_SLOTS-unset}"
EOF
    chmod +x "$BIN/docker"
}

fake_pool() {
    export HELIX_JOBPOOL="$FAKE"
    cat > "$FAKE" <<'EOF'
#!/bin/sh
case "$1" in
    '') if [ -n "${FAKE_NO_GROW-}" ]; then echo "usage: jobpool hold [-n N] -- CMD..." >&2
        else echo "usage: jobpool hold [-n N] [--grow FILE] -- CMD..." >&2; fi
        exit 2 ;;
esac
echo "$*" >> "$FAKE_LOG"
case "$1" in
    target) echo 7 ;;
    hold) shift; g=
        while [ "$1" != -- ]; do [ "$1" = --grow ] && { g=$2; shift; }; shift; done; shift
        [ -z "$g" ] || echo "${FAKE_SLOTS:-5}" > "$g"
        JOBPOOL_SLOTS=${FAKE_SLOTS:-5} exec "$@" ;;
    exec) echo "exec MAKEFLAGS=[${MAKEFLAGS-}]" >> "$FAKE_LOG"; shift 2; exec "$@" ;;
    docker-args) echo "--volume=/pool:$2" ;;
    container-env) echo "exec 3<>$2/fifo 4<>$2/fifo && export MAKEFLAGS=-j\\ --jobserver-auth=3,4" ;;
    *) exit 2 ;;
esac
EOF
    chmod +x "$FAKE"
}

no_pool() {
    unset HELIX_JOBPOOL
    unset -f jobpool 2>/dev/null || true
    PATH="$BIN:$(path_without_jobpool)"
    export PATH
}

test_shell() {
    printf '#!/bin/sh\necho "BATS $*"\n[ ! -f "${HELIX_JOBS_FILE-}" ] || echo "FILE $(cat "$HELIX_JOBS_FILE")"\n' > "$BIN/bats"
    printf '#!/bin/sh\n' > "$BIN/parallel"
    chmod +x "$BIN/bats" "$BIN/parallel"
    mkdir -p "$BATS_TEST_TMPDIR/tmp"
    (cd "$(scratch_tree)" && env TMPDIR="$BATS_TEST_TMPDIR/tmp" BATS_ALL=1 PATH="$BIN:$(path_without_jobpool)" make -s --no-print-directory test-shell 2>&1)
}

@test "make test-shell runs bats on the pool's growing slot file" {
    fake_pool
    run test_shell
    [ "$status" -eq 0 ]
    contains "BATS --jobs 2 --parallel-binary-name $(scratch_tree)/scripts/parallel-jobs-file.sh --no-parallelize-within-files tests/shell/test_" "$output"
    contains "FILE 5" "$output"
    # A third of the fake pool's target of 7, and a slot file to grow.
    grep -q '^hold --min 2 --grow .*/slots -- ' "$FAKE_LOG"
    [ -z "$(ls -A "$BATS_TEST_TMPDIR/tmp")" ]
    # One slot still runs in parallel: the file can grow past it.
    FAKE_SLOTS=1 run test_shell
    contains "BATS --jobs 2 --parallel-binary-name" "$output"
    contains "FILE 1" "$output"
}

@test "make test-shell without jobpool runs bats on every core, as before" {
    no_pool
    run test_shell
    [ "$status" -eq 0 ]
    contains "BATS --jobs $(nproc) --no-parallelize-within-files tests/shell/test_" "$output"
    ! contains "FILE" "$output"
}

@test "pool-docker: a container make joins the pool and loses its -j" {
    fake_pool
    export PATH="$BIN:$PATH"
    run "$POOL_DOCKER" docker run --rm -v /a:/b img make PLATFORM_TARGET=pi -j8 all
    [ "$status" -eq 0 ]
    [ "${lines[0]}" = run ]
    [ "${lines[1]}" = "--volume=/pool:/run/jobpool" ]
    [ "${lines[2]}" = --rm ]
    [ "${lines[5]}" = img ]
    [ "${lines[6]}" = sh ]
    [ "${lines[7]}" = -c ]
    [ "${lines[9]}" = make ]
    [ "${lines[10]}" = PLATFORM_TARGET=pi ]
    [ "${lines[11]}" = all ]
    grep -qx 'exec -- docker run --volume=/pool:/run/jobpool --rm -v /a:/b img sh -c .*' "$FAKE_LOG"
}

@test "pool-docker: without jobpool, with JOBPOOL=0 or when the pool will not start, the command is untouched" {
    local want
    want=$(printf '%s\n' run --rm img make -j8 all "ENV JOBPOOL_SLOTS=unset")
    no_pool
    run "$POOL_DOCKER" docker run --rm img make -j8 all
    [ "$output" = "$want" ]
    fake_pool
    JOBPOOL=0 run "$POOL_DOCKER" docker run --rm img make -j8 all
    [ "$output" = "$want" ]
    JOBPOOL=0 run "$POOL_DOCKER" docker run --rm idf bash -c 'idf.py build'
    [ "$output" = "$(printf '%s\n' run --rm idf bash -c 'idf.py build' "ENV JOBPOOL_SLOTS=unset")" ]
    no_pool
    run "$POOL_DOCKER" docker run --rm idf bash -c 'idf.py build'
    [ "$output" = "$(printf '%s\n' run --rm idf bash -c 'idf.py build' "ENV JOBPOOL_SLOTS=unset")" ]
    # No pool, no ninja fetch.
    [ ! -e "$HELIX_NINJA_CACHE" ]
    fake_pool
    sed -i 's/^    docker-args) .*/    docker-args) exit 1 ;;/' "$FAKE"
    run "$POOL_DOCKER" docker run --rm img make -j8 all
    [ "$output" = "$want" ]
}

