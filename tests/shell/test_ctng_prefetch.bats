#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# docker/ctng-prefetch.sh: a tarball is kept only when its SHA-512 matches
# crosstool-NG's, and a mirror that serves other bytes is passed over for the
# next one. Offline: `fetch` is a stub that copies from a directory tree laid
# out by URL.

PREFETCH="$BATS_TEST_DIRNAME/../../docker/ctng-prefetch.sh"

setup() {
    source tests/shell/helpers.bash
    W=$BATS_TEST_TMPDIR
    mkdir -p "$W/bin" "$W/home" "$W/srv" "$W/ctlib/packages/gmp/6.2.1"

    # The stub serves $W/srv/<url without scheme> and logs every URL it is asked for.
    cat > "$W/bin/fetch" <<'EOF'
#!/bin/sh
echo "$1" >> "$FETCH_LOG"
src="$SRV/${1#*://}"
[ -f "$src" ] || exit 8
cp "$src" "$2"
EOF
    chmod +x "$W/bin/fetch"
    export PATH="$W/bin:$PATH" SRV="$W/srv" FETCH_LOG="$W/fetch.log" HOME="$W/home" CT_LIB_DIR="$W/ctlib"

    printf 'the real gmp tarball\n' > "$W/good"
    printf '<html>blocked</html>\n' > "$W/bad"
    printf 'sha512 gmp-6.2.1.tar.xz %s\n' "$(sha512sum "$W/good" | cut -d' ' -f1)" \
        > "$W/ctlib/packages/gmp/6.2.1/chksum"
    printf 'CT_LOCAL_TARBALLS_DIR="${HOME}/src"\nCT_GMP_VERSION="6.2.1"\n' > "$W/.config"
}

serve() {   # serve <url-without-scheme> <file>
    mkdir -p "$(dirname "$W/srv/$1")"
    cp "$2" "$W/srv/$1"
}

@test "a mirror serving the wrong bytes is passed over for the next one" {
    serve ftpmirror.gnu.org/gnu/gmp/gmp-6.2.1.tar.xz "$W/bad"
    serve ftp.gnu.org/gnu/gmp/gmp-6.2.1.tar.xz "$W/good"

    run sh "$PREFETCH" "$W/.config"

    [ "$status" -eq 0 ]
    contains "bad sha512 for gmp-6.2.1.tar.xz from https://ftpmirror.gnu.org" "$output"
    cmp "$W/home/src/gmp-6.2.1.tar.xz" "$W/good"
    [ ! -e "$W/home/src/gmp-6.2.1.tar.xz.part" ]
    # Only the selected package is fetched.
    run grep -cv '/gmp-6\.2\.1\.tar\.xz$' "$FETCH_LOG"
    [ "$output" = 0 ]
}

@test "no tarball is kept when no mirror serves the expected digest" {
    serve ftpmirror.gnu.org/gnu/gmp/gmp-6.2.1.tar.xz "$W/bad"
    serve sources.buildroot.net/gmp/gmp-6.2.1.tar.xz "$W/bad"

    run sh "$PREFETCH" "$W/.config"

    [ "$status" -eq 0 ]
    contains "no mirror served a verified gmp-6.2.1.tar.xz" "$output"
    [ -z "$(ls -A "$W/home/src")" ]
}

@test "a corrupt tarball already in the directory is replaced, a verified one is kept" {
    mkdir -p "$W/home/src"
    cp "$W/bad" "$W/home/src/gmp-6.2.1.tar.xz"
    serve ftpmirror.gnu.org/gnu/gmp/gmp-6.2.1.tar.xz "$W/good"

    run sh "$PREFETCH" "$W/.config"
    [ "$status" -eq 0 ]
    cmp "$W/home/src/gmp-6.2.1.tar.xz" "$W/good"

    : > "$FETCH_LOG"
    run sh "$PREFETCH" "$W/.config"
    [ "$status" -eq 0 ]
    contains "gmp-6.2.1.tar.xz already present and verified" "$output"
    [ ! -s "$FETCH_LOG" ]
}
