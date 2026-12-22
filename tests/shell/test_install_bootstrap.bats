#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/install.sh is the bootstrap behind the one-line install URL on main.
# It downloads the release-bundled installer and runs it with the caller's
# arguments; these cases fake the download so nothing leaves the machine.

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    BOOTSTRAP="$PWD/scripts/install.sh"
    export TMPDIR="$BATS_TEST_TMPDIR/tmp"
    mkdir -p "$TMPDIR"
    # The installer a download delivers: it reports its arguments.
    FAKE_INSTALLER="$BATS_TEST_TMPDIR/fake-installer.sh"
    printf '#!/bin/sh\necho "installer ran with: $*"\n' > "$FAKE_INSTALLER"
    URL_LOG="$BATS_TEST_TMPDIR/url.log"
}

# curl that records the URL it was asked for and writes the fake installer to -o.
mock_curl_serving() {
    local body="$1"
    mock_command_script "curl" "
out=''; url=''
while [ \$# -gt 0 ]; do
    case \"\$1\" in
        -o) out=\"\$2\"; shift 2 ;;
        -*) shift ;;
        *) url=\"\$1\"; shift ;;
    esac
done
echo \"\$url\" >> \"$URL_LOG\"
cp \"$body\" \"\$out\""
}

@test "one run: the release installer is downloaded, gets the arguments and the exit status, and is removed" {
    printf '#!/bin/sh\necho "installer ran with: $*"\nexit 7\n' > "$FAKE_INSTALLER"
    mock_curl_serving "$FAKE_INSTALLER"
    run sh "$BOOTSTRAP" --update --yes
    [ "$status" -eq 7 ]
    [ "$output" = "installer ran with: --update --yes" ]
    [ "$(cat "$URL_LOG")" = "https://releases.helixscreen.org/install.sh" ]
    [ -z "$(find "$TMPDIR" -name 'helixscreen-install.*')" ]
}

@test "a failed or empty download runs nothing" {
    : > "$BATS_TEST_TMPDIR/empty.sh"
    mock_curl_serving "$BATS_TEST_TMPDIR/empty.sh"
    run sh "$BOOTSTRAP"
    [ "$status" -ne 0 ]
    contains "empty installer" "$output"

    mock_command_script "curl" "exit 22"
    run sh "$BOOTSTRAP"
    [ "$status" -ne 0 ]
    lacks "installer ran" "$output"
}

# GNU wget answers --version and takes --tries; BusyBox wget fails on both.
@test "without curl, wget downloads, asked for one try only where it can be" {
    # sandbox-gap-reviewed: the replaced PATH holds only a mock wget and links
    # to sh, cp, rm and cat, so nothing here can reach the host.
    local flavor tries bin tool
    while read -r flavor tries; do
        bin="$BATS_TEST_TMPDIR/wget-$flavor"
        mkdir -p "$bin"
        cat > "$bin/wget" <<EOF
#!/bin/sh
if [ "\$1" = "--version" ]; then
    [ "$flavor" = gnu ] && { echo "GNU Wget 1.21.4 built on linux-gnu."; exit 0; }
    exit 1
fi
echo "\$*" >> "$bin/args"
out=''
while [ \$# -gt 0 ]; do
    case "\$1" in
        -O) out="\$2"; shift 2 ;;
        *) shift ;;
    esac
done
cp "$FAKE_INSTALLER" "\$out"
EOF
        chmod +x "$bin/wget"
        for tool in sh cp rm cat; do ln -s "$(command -v "$tool")" "$bin/$tool"; done
        run env PATH="$bin" sh "$BOOTSTRAP" --local x.zip
        [ "$status" -eq 0 ] && [ "$output" = "installer ran with: --local x.zip" ] || fail "$flavor: $output"
        case "$tries" in
            one) contains "--tries=1" "$(cat "$bin/args")" || fail "$flavor" ;;
            none) lacks "--tries" "$(cat "$bin/args")" || fail "$flavor" ;;
        esac
    done <<'EOF'
gnu one
busybox none
EOF
}

# A wget on PATH that records its arguments and, for --version, answers as
# GNU wget ("gnu") or fails as BusyBox wget does.
_bootstrap_wget_args() {
    # sandbox-gap-reviewed: the replaced PATH holds only a mock wget and links
    # to sh, cp, rm and cat, so nothing here can reach the host.
    local flavor="$1" bin="$BATS_TEST_TMPDIR/wget-$1"
    mkdir -p "$bin"
    cat > "$bin/wget" <<EOF
#!/bin/sh
if [ "\$1" = "--version" ]; then
    [ "$flavor" = gnu ] && { echo "GNU Wget 1.21.4 built on linux-gnu."; exit 0; }
    exit 1
fi
echo "\$*" >> "$bin/args"
out=''
while [ \$# -gt 0 ]; do
    case "\$1" in
        -O) out="\$2"; shift 2 ;;
        *) shift ;;
    esac
done
cp "$FAKE_INSTALLER" "\$out"
EOF
    chmod +x "$bin/wget"
    for tool in sh cp rm cat; do ln -s "$(command -v "$tool")" "$bin/$tool"; done
    run env PATH="$bin" sh "$BOOTSTRAP"
    [ "$status" -eq 0 ] || return 1
    cat "$bin/args"
}
