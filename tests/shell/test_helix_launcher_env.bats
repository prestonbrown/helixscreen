#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for helix-launcher.sh environment handling:
# - Env file parsing, limits and trust gate
# - Environment variable precedence
# - The refusal handoff to the app, malloc arena cap, heap diagnostics

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LAUNCHER="$WORKTREE_ROOT/scripts/helix-launcher.sh"

setup() {
    load helpers
    skip_line_tracking
    # helix-launcher.sh runs `killall helix-watchdog helix-screen ...`, which is
    # not scoped to this test. bats runs FILES in parallel, so an unmocked run
    # reaches across and kills the long-lived instance test_headless_display.bats
    # is driving - it dies cleanly mid-startup and that test fails for no reason
    # of its own.
    mock_command_script "killall" 'exit 0'

    # The launcher's trust gate refuses a group-writable env file, and this
    # suite's `cat >` fixtures inherit the host umask (0002 on this dev box
    # lands 0664). Every fixture here must read as a trusted 0644 file.
    umask 022

    # Create a mock install layout so the launcher can find binaries
    export MOCK_INSTALL="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$MOCK_INSTALL/bin"
    mkdir -p "$MOCK_INSTALL/config"

    # Create fake binaries that just exit
    printf '#!/bin/sh\nexit 0\n' > "$MOCK_INSTALL/bin/helix-screen"
    printf '#!/bin/sh\nexit 0\n' > "$MOCK_INSTALL/bin/helix-splash"
    chmod +x "$MOCK_INSTALL/bin/helix-screen" "$MOCK_INSTALL/bin/helix-splash"
    # No watchdog — launcher will run helix-screen directly

    # The shipped launcher's own parse functions, for the cases that call one
    # directly. An extraction that finds nothing fails here.
    {
        awk '/^log\(\) \{/{f=1} f{print} f&&/^}$/{exit}' "$LAUNCHER"
        awk '/^helix_env_stat\(\) \{/{f=1} f{print} /^helix_load_env_file\(\) \{/{g=1} g&&/^}$/{exit}' "$LAUNCHER"
    } > "$BATS_TEST_TMPDIR/env_parse.sh"
    grep -q '^helix_load_env_file() {' "$BATS_TEST_TMPDIR/env_parse.sh"
    grep -q '^log() {' "$BATS_TEST_TMPDIR/env_parse.sh"

    # Create a mock helix-screen that writes its args to a file for inspection
    cat > "$MOCK_INSTALL/bin/helix-screen" << 'MOCKEOF'
#!/bin/sh
# Write all args to a file for test inspection
for arg in "$@"; do
    echo "$arg"
done > "$MOCK_INSTALL/helix_screen_args.txt"
exit 0
MOCKEOF
    chmod +x "$MOCK_INSTALL/bin/helix-screen"
}

@test "comment and blank lines in the env file are skipped" {
    local file
    file=$(printf '# a comment\n#MOONRAKER_HOST=commented\n\nMOONRAKER_PORT=7125\n')
    [ "$(print_env_from_file MOONRAKER_HOST "$file")" = "" ]
    [ "$(print_env_from_file MOONRAKER_PORT "$file")" = "7125" ]
}

# Precedence: environment > env file > hardcoded default

@test "a skipped env-file line says so under HELIX_DEBUG=1 and is silent otherwise" {
    # The skip is the precedence rule acting; without a trace of it, an
    # operator's file value looks accepted and discarded. Run the SHIPPED
    # launcher in query mode (--print-env NAME): it performs the same
    # env-file parse startup does, prints the resolved value on stdout and
    # the note on stderr, and exits before any display side effect or
    # daemon - so what ships is exactly what is asserted here.
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    rm -f "$MOCK_INSTALL/helix_screen_args.txt"
    cat > "$MOCK_INSTALL/config/helixscreen.env" << 'EOF'
MOONRAKER_HOST=from-file
EOF
    HELIX_DEBUG=1 MOONRAKER_HOST=from-env \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/loud.log"
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "from-env" ]
    grep -q 'MOONRAKER_HOST already set in environment; file value ignored' "$BATS_TEST_TMPDIR/loud.log"
    HELIX_DEBUG=0 MOONRAKER_HOST=from-env \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > /dev/null 2> "$BATS_TEST_TMPDIR/quiet.log"
    [ ! -s "$BATS_TEST_TMPDIR/quiet.log" ]
    # Query mode launched nothing.
    [ ! -e "$MOCK_INSTALL/helix_screen_args.txt" ]
}

@test "a duplicate env-file key names the file, not the environment, as the winner" {
    # When the same key appears twice, what outranked the second line is the
    # FIRST line of the same file, not the shell environment - and the note
    # must say so, or the operator goes hunting for an env var that is not
    # set anywhere.
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    cat > "$MOCK_INSTALL/config/helixscreen.env" << 'EOF'
MOONRAKER_HOST=first
MOONRAKER_HOST=second
EOF
    HELIX_DEBUG=1 "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/dup.log"
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "first" ]
    grep -q 'MOONRAKER_HOST already set by an earlier line of this file; this value ignored' "$BATS_TEST_TMPDIR/dup.log"
    if grep -q 'already set in environment' "$BATS_TEST_TMPDIR/dup.log"; then
        fail "note blames the environment for a duplicate key in the file"
    fi
}

@test "the launcher reads the tolerated line shapes, and the first duplicate wins" {
    local shape want got
    while IFS='|' read -r shape want; do
        got=$(print_env_from_file HELIX_FB_DEVICE "$(printf '%b' "$shape")" </dev/null)
        [ "$got" = "$want" ] || { echo "[$shape] read as [$got], want [$want]"; return 1; }
    done <<'EOF'
HELIX_FB_DEVICE=/dev/fb1|/dev/fb1
   HELIX_FB_DEVICE=/dev/fb2|/dev/fb2
HELIX_FB_DEVICE=/dev/fb3   |/dev/fb3
export HELIX_FB_DEVICE=/dev/fb4|/dev/fb4
export   HELIX_FB_DEVICE=/dev/fb5|/dev/fb5
HELIX_FB_DEVICE='/dev/fb6'|/dev/fb6
HELIX_FB_DEVICE="/dev/fb7"|/dev/fb7
HELIX_FB_DEVICE=/dev/fb8 # trailing note|/dev/fb8
HELIX_FB_DEVICE=/dev/fb9\r|/dev/fb9
  export HELIX_FB_DEVICE=/dev/fb10|/dev/fb10
\tHELIX_FB_DEVICE=/dev/fb11|/dev/fb11
HELIX_FB_DEVICE=/first\nHELIX_FB_DEVICE=/second|/first
EOF
}

@test "a malformed line and an invalid name warn without dropping later lines" {
    local file
    file=$(printf 'NOT A VAR\nBAD-NAME=value\nMOONRAKER_HOST=localhost')
    [ "$(print_env_from_file MOONRAKER_HOST "$file")" = "localhost" ]
    [ "$(grep -cE 'warning.*(ignored malformed line|invalid variable name)' "$BATS_TEST_TMPDIR/parse.log")" = "2" ]
}

# Trust gate: the parse evaluates file lines, so owner and mode decide whether
# the file is read at all. A refused file is skipped with a warning naming the
# fix; the launcher comes up (or answers --print-env) on defaults. Coverage of
# both branches of the owner rule needs uids the test user cannot produce, so
# `stat` is faked on PATH for those (same technique as the heap-diag uname).

# Fake stat answering the gate's exact question (`stat -L -c '%u %a' FILE`)
# with a fixed uid/mode pair, on every call alike - so a self-heal re-stat
# reports the same mode the first one did. FAKE_STAT_FAIL=1 makes it fail
# outright, standing in for a rootfs with no usable stat. Any other invocation
# fails too, so the BSD fallback form never reaches a real stat mid-test.
make_fake_stat() {
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    printf '#!/bin/sh\n[ "${FAKE_STAT_FAIL:-0}" = "1" ] && exit 1\n[ "$1" = "-L" ] && [ "$2" = "-c" ] && echo "${FAKE_STAT_UID:-0} ${FAKE_STAT_MODE:-644}" || exit 1\n' \
        > "$BATS_TEST_TMPDIR/fakebin/stat"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/stat"
}

# Per-path fake stat for the printer_data layout: each `PATH UID MODE` line in
# $BATS_TEST_TMPDIR/statmap answers `stat -L -c '%u %a' PATH`, and a path with
# no line fails. `id -u` reports 0, so the launcher judges as root, the way the
# SysV firmware devices run it.
make_fake_stat_map() {
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    cat > "$BATS_TEST_TMPDIR/fakebin/stat" <<'FAKE'
#!/bin/sh
[ "$1" = "-L" ] && [ "$2" = "-c" ] || exit 1
if [ "$3" = "%h" ]; then
    if [ -f "$BATS_TEST_TMPDIR/nlinkmap" ]; then
        while read -r p n; do
            [ "$p" = "$4" ] && { echo "$n"; exit 0; }
        done < "$BATS_TEST_TMPDIR/nlinkmap"
    fi
    echo 1
    exit 0
fi
while read -r p u m; do
    [ "$p" = "$4" ] && { echo "$u $m"; exit 0; }
done < "$BATS_TEST_TMPDIR/statmap"
exit 1
FAKE
    printf '#!/bin/sh\n[ "$1" = "-u" ] && echo 0 && exit 0\nexec /usr/bin/id "$@"\n' \
        > "$BATS_TEST_TMPDIR/fakebin/id"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/stat" "$BATS_TEST_TMPDIR/fakebin/id"
}

# The Snapmaker U1 layout: config/helixscreen.env links into printer_data
# owned by the Klipper user (uid 1000), where Mainsail and Fluidd save it.
# Arguments are the modes/owners that vary per test.
make_u1_layout() {
    local link_dir_uid="$1" real_dir_mode="$2" file_uid="$3"
    mkdir -p "$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
    printf 'MOONRAKER_HOST=u1-web-edited.local\n' \
        > "$BATS_TEST_TMPDIR/printer_data/config/helixscreen/helixscreen.env"
    ln -s "$BATS_TEST_TMPDIR/printer_data/config/helixscreen/helixscreen.env" \
        "$MOCK_INSTALL/config/helixscreen.env"
    local real real_dir
    real=$(readlink -f "$MOCK_INSTALL/config/helixscreen.env")
    real_dir="${real%/*}"
    {
        echo "$MOCK_INSTALL/config/helixscreen.env $file_uid 644"
        echo "$real $file_uid 644"
        echo "$MOCK_INSTALL/config $link_dir_uid 755"
        echo "$real_dir 1000 $real_dir_mode"
    } > "$BATS_TEST_TMPDIR/statmap"
}

run_launcher_as_root() {
    env -u MOONRAKER_HOST PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/gate.log"
}

@test "a root launcher loads a symlinked env file owned by the printer_data user (U1)" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat_map
    make_u1_layout 0 755 1000
    run_launcher_as_root
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "u1-web-edited.local" ]
    [ ! -s "$BATS_TEST_TMPDIR/gate.log" ]
}

@test "printer_data user trust is refused, naming the fix, when owner or mode is wrong" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat_map
    local name link_uid dir_mode file_uid config_mode want real log
    while IFS='|' read -r name link_uid dir_mode file_uid config_mode want; do
        rm -rf "$BATS_TEST_TMPDIR/printer_data" "$MOCK_INSTALL/config/helixscreen.env"
        make_u1_layout "$link_uid" "$dir_mode" "$file_uid"
        sed -i.bak "s|^$MOCK_INSTALL/config 0 755\$|$MOCK_INSTALL/config 0 $config_mode|" "$BATS_TEST_TMPDIR/statmap"
        real=$(readlink -f "$MOCK_INSTALL/config/helixscreen.env")
        want="${want//REALDIR/${real%/*}}"
        want="${want//CONFIGDIR/$MOCK_INSTALL/config}"
        run_launcher_as_root </dev/null || true
        log=$(cat "$BATS_TEST_TMPDIR/gate.log")
        [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "" ] || { echo "row $name: loaded"; return 1; }
        [[ "$log" == *"$want"* ]] || { echo "row $name: no [$want] in: $log"; return 1; }
        # The owner is right and only a write bit is wrong: chowning the file
        # to root would be undone by the next web-UI save.
        [ "$name" != "writable printer_data dir" ] || [[ "$log" != *chown* ]] ||
            { echo "row $name: advises chown"; return 1; }
    done <<'EOF'
writable printer_data dir|0|775|1000|755|fix: chmod g-w,o-w REALDIR)
writable link dir|0|755|1000|775|fix: chmod g-w,o-w CONFIGDIR)
link placed by a stranger|12345|755|1000|755|owned by uid 1000
file not owned by dir owner|0|755|12345|755|chown 1000 
file owner named|0|755|12345|755|owned by uid 12345
EOF
}

@test "a writable directory inherited from the environment does not shape the refusal" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat_map
    printf 'MOONRAKER_HOST=planted.local\n' > "$MOCK_INSTALL/config/helixscreen.env"
    local real
    real=$(readlink -f "$MOCK_INSTALL/config/helixscreen.env")
    {
        echo "$MOCK_INSTALL/config/helixscreen.env 1000 644"
        echo "$real 1000 644"
        echo "$MOCK_INSTALL/config 0 755"
    } > "$BATS_TEST_TMPDIR/statmap"
    _hef_wdir="1000 /inherited" run_launcher_as_root
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "" ]
    grep -qF "chown root:root" "$BATS_TEST_TMPDIR/gate.log"
    lacks "/inherited" "$(cat "$BATS_TEST_TMPDIR/gate.log")"
}

@test "a 0644 env file loads when root owns it and is refused when a third user does" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat
    local conf="$MOCK_INSTALL/config/helixscreen.env" uid want log
    printf 'MOONRAKER_HOST=owned.local\n' > "$conf"
    while IFS='|' read -r uid want log; do
        env -u MOONRAKER_HOST PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" FAKE_STAT_UID="$uid" FAKE_STAT_MODE=644 \
            "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST </dev/null \
            > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/gate.log"
        [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "$want" ] || { echo "uid $uid: wrong value"; return 1; }
        if [ -z "$log" ]; then
            [ ! -s "$BATS_TEST_TMPDIR/gate.log" ] || { echo "uid $uid: unexpected warning"; return 1; }
        else
            grep -qF "$log" "$BATS_TEST_TMPDIR/gate.log" || { echo "uid $uid: no [$log]"; return 1; }
        fi
    done <<EOF
0|owned.local|
12345||owned by uid 12345
12345||chown root:root $conf && chmod 644 $conf
EOF
}

@test "a group-writable env file is repaired to 0644 and loaded, directly or through a link" {
    # A write bit on a file the owner rule already accepted is a shipping
    # fault: web updates and deploys land the file without pinning it, and a
    # refusal would blank settings on every update.
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    local conf="$MOCK_INSTALL/config/helixscreen.env" shape target
    for shape in direct link; do
        rm -f "$conf"
        target="$conf"
        if [ "$shape" = link ]; then
            mkdir -p "$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
            target="$BATS_TEST_TMPDIR/printer_data/config/helixscreen/helixscreen.env"
            ln -s "$target" "$conf"
        fi
        printf 'MOONRAKER_HOST=self-healed.local\n' > "$target"
        chmod 664 "$target"
        env -u MOONRAKER_HOST "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
            > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/heal.log"
        [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "self-healed.local" ] || { echo "$shape: not loaded"; return 1; }
        grep -q "repaired .* from mode 664 to 0644" "$BATS_TEST_TMPDIR/heal.log" || { echo "$shape: no note"; return 1; }
        [ "$(stat -c '%a' "$target")" = "644" ] || { echo "$shape: mode not repaired"; return 1; }
        [ "$shape" = direct ] || [ -L "$conf" ] || { echo "$shape: link replaced"; return 1; }
    done
}

@test "world-writable env file stays refused when the mode cannot be repaired, and is never evaluated" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    printf '#!/bin/sh\nexit 1\n' > "$BATS_TEST_TMPDIR/fakebin/chmod"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/chmod"
    printf 'MOONRAKER_HOST=$(touch "$BATS_TEST_TMPDIR/pwned")\n' \
        > "$MOCK_INSTALL/config/helixscreen.env"
    chmod 666 "$MOCK_INSTALL/config/helixscreen.env"
    env -u MOONRAKER_HOST \
        PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/refuse.log"
    # Refusal skips the file; it does not abort the launcher.
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "" ]
    grep -q "group- or world-writable" "$BATS_TEST_TMPDIR/refuse.log"
    grep -q "mode 666" "$BATS_TEST_TMPDIR/refuse.log"
    grep -qF "chmod 644 $MOCK_INSTALL/config/helixscreen.env" "$BATS_TEST_TMPDIR/refuse.log"
    # The repair could not run, so the command substitution in the refused
    # line never did either.
    [ ! -e "$BATS_TEST_TMPDIR/pwned" ]
    [ "$(stat -c '%a' "$MOCK_INSTALL/config/helixscreen.env")" = "666" ]
}

@test "a repair that does not change what stat reports still refuses the file" {
    # The re-stat after chmod is fail-closed: the fake stat keeps reporting
    # 0664 no matter what happened on disk, so the file is refused even though
    # the chmod itself succeeded.
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat
    printf 'MOONRAKER_HOST=never-loaded\n' > "$MOCK_INSTALL/config/helixscreen.env"
    chmod 644 "$MOCK_INSTALL/config/helixscreen.env"
    env -u MOONRAKER_HOST \
        PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" \
        FAKE_STAT_UID=0 FAKE_STAT_MODE=664 \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/refuse.log"
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "" ]
    grep -q "group- or world-writable" "$BATS_TEST_TMPDIR/refuse.log"
}

@test "env file whose owner or mode cannot be read is refused, not assumed safe" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat
    make_fake_ls
    printf 'MOONRAKER_HOST=never-loaded\n' > "$MOCK_INSTALL/config/helixscreen.env"
    env -u MOONRAKER_HOST \
        PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" FAKE_STAT_FAIL=1 FAKE_LS_RAW= \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/refuse.log"
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "" ]
    grep -q "cannot determine owner/mode" "$BATS_TEST_TMPDIR/refuse.log"
}

# No stat at all: Forge-X's BusyBox (AD5M) ships without the applet, so the
# trust gate reads owner, mode and link count from `ls -lnLd` instead.

# A stat that is not there: BusyBox answers a missing applet like this.
make_no_stat() {
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    printf '#!/bin/sh\necho "stat: applet not found" >&2\nexit 127\n' \
        > "$BATS_TEST_TMPDIR/fakebin/stat"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/stat"
}

# Fake ls answering `ls -lnLd PATH` in BusyBox's column layout from
# FAKE_LS_PERM / FAKE_LS_NLINK / FAKE_LS_UID; FAKE_LS_RAW (set, even empty)
# replaces the whole line. Every other invocation reaches the real ls.
make_fake_ls() {
    mkdir -p "$BATS_TEST_TMPDIR/fakebin"
    cat > "$BATS_TEST_TMPDIR/fakebin/ls" <<FAKE
#!/bin/sh
if [ "\$1" = "-lnLd" ]; then
    if [ -n "\${FAKE_LS_RAW+x}" ]; then
        [ -n "\$FAKE_LS_RAW" ] && echo "\$FAKE_LS_RAW"
        exit 0
    fi
    echo "\${FAKE_LS_PERM:--rw-r--r--}    \${FAKE_LS_NLINK:-1} \${FAKE_LS_UID:-0}        0              42 Oct 15 12:00 \$2"
    exit 0
fi
exec $(command -v ls) "\$@"
FAKE
    chmod +x "$BATS_TEST_TMPDIR/fakebin/ls"
}

run_launcher_no_stat() {
    env -u MOONRAKER_HOST PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" "$@" \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env MOONRAKER_HOST \
        > "$BATS_TEST_TMPDIR/value.out" 2> "$BATS_TEST_TMPDIR/gate.log"
}

@test "with no stat, the trust gate judges owner and mode from ls" {
    # The fake ls keeps reporting a write bit after the chmod, so those rows
    # refuse only if the letters convert to the octal mode the mask reads.
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_no_stat
    make_fake_ls
    printf 'MOONRAKER_HOST=busybox-ls.local\n' > "$MOCK_INSTALL/config/helixscreen.env"
    local uid perm raw want log
    local -a fake
    while IFS='|' read -r uid perm raw want log; do
        fake=(FAKE_LS_UID="$uid" FAKE_LS_PERM="$perm")
        [ -z "$raw" ] || fake=(FAKE_LS_RAW="$raw")
        run_launcher_no_stat "${fake[@]}" </dev/null || true
        [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "$want" ] || { echo "row $uid $perm $raw: wrong value"; return 1; }
        if [ -z "$log" ]; then
            [ ! -s "$BATS_TEST_TMPDIR/gate.log" ] || { echo "row $uid $perm: unexpected warning"; return 1; }
        else
            grep -qF "$log" "$BATS_TEST_TMPDIR/gate.log" || { echo "row $uid $perm $raw: no [$log]"; return 1; }
        fi
    done <<'EOF'
0|-rw-r--r--||busybox-ls.local|
12345|-rw-rw-r--|||owned by uid 12345
0|-rw-rw-r--|||mode 664) is group- or world-writable
||ls: unrecognized option: n||cannot determine owner/mode
root|-rw-r--r--|||cannot determine owner/mode
0|-rw-r--r-x-|||cannot determine owner/mode
EOF
}

@test "ls permission letters convert to the octal mode stat would print" {
    make_fake_ls
    export PATH="$BATS_TEST_TMPDIR/fakebin:$PATH"
    . "$BATS_TEST_TMPDIR/env_parse.sh"
    local perm want
    while read -r perm want; do
        [ "$(FAKE_LS_UID=7 FAKE_LS_NLINK=3 FAKE_LS_PERM="$perm" helix_ls_stat /x)" = "7 $want 3" ] ||
            { echo "$perm -> $(FAKE_LS_UID=7 FAKE_LS_NLINK=3 FAKE_LS_PERM="$perm" helix_ls_stat /x), want $want"; return 1; }
    done <<'CASES'
-rw-r--r-- 644
-rw-rw-rw- 666
---------- 0
-rwxr-xr-x 755
-rwsr-xr-x 4755
-rwSr--r-- 4644
-rwxr-sr-x 2755
-rw-r-Sr-- 2644
drwxrwxrwt 1777
drwxr-xr-T 1754
-rwsr-sr-t 7755
-rw-r--r--. 644
-rw-r--r--+ 644
lrwxrwxrwx 777
CASES
    [ "$(FAKE_LS_NLINK=2 helix_env_nlink /x)" = "2" ]
    [ "$(FAKE_LS_UID=0 FAKE_LS_PERM=-rw-r--r-- helix_env_stat /x)" = "0 644" ]
    [ -z "$(FAKE_LS_RAW='total 0' helix_ls_stat /x)" ]
    [ -z "$(FAKE_LS_NLINK=x helix_ls_stat /x)" ]
}

@test "with no stat, BusyBox's own ls passes a symlinked 0644 env file" {
    command -v busybox >/dev/null 2>&1 || skip "busybox not installed"
    busybox ls -lnLd / >/dev/null 2>&1 || skip "this busybox has no ls -lnLd"
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_no_stat
    printf '#!/bin/sh\nexec busybox ls "$@"\n' > "$BATS_TEST_TMPDIR/fakebin/ls"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/ls"
    mkdir -p "$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
    printf 'MOONRAKER_HOST=forge-x.local\n' \
        > "$BATS_TEST_TMPDIR/printer_data/config/helixscreen/helixscreen.env"
    chmod 644 "$BATS_TEST_TMPDIR/printer_data/config/helixscreen/helixscreen.env"
    ln -s "$BATS_TEST_TMPDIR/printer_data/config/helixscreen/helixscreen.env" \
        "$MOCK_INSTALL/config/helixscreen.env"
    run_launcher_no_stat
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "forge-x.local" ]
    [ ! -s "$BATS_TEST_TMPDIR/gate.log" ]
}

# The launcher's --print-env answer for NAME, with the env file holding the
# literal text in $2.
print_env_from_file() {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    printf '%s\n' "$2" > "$MOCK_INSTALL/config/helixscreen.env"
    chmod 644 "$MOCK_INSTALL/config/helixscreen.env"
    env -u "$1" "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env "$1" \
        2> "$BATS_TEST_TMPDIR/parse.log"
}

@test "shell syntax in a value is never run or expanded, and its key is skipped" {
    local key value got
    while IFS='|' read -r key value; do
        got=$(HOME=/root print_env_from_file "$key" "$key=${value//PWNED/$BATS_TEST_TMPDIR/pwned}" </dev/null)
        [ ! -e "$BATS_TEST_TMPDIR/pwned" ] || { echo "$value: ran"; return 1; }
        [ "$got" = "" ] || { echo "$value: exported [$got]"; return 1; }
        grep -q "$key holds shell syntax" "$BATS_TEST_TMPDIR/parse.log" || { echo "$value: no reason"; return 1; }
        grep -q "write the final value itself" "$BATS_TEST_TMPDIR/parse.log" || { echo "$value: no advice"; return 1; }
    done <<'EOF'
MOONRAKER_HOST|$(touch PWNED)
MOONRAKER_HOST|`touch PWNED`
HELIX_REMOTE_HTTP_TOKEN|$(openssl rand -hex 16)
HELIX_REMOTE_HTTP_TOKEN|${SECRET}
MOONRAKER_HOST|$HOME/x
EOF
    # A lone $ before a digit is plain text.
    [ "$(print_env_from_file MOONRAKER_HOST 'MOONRAKER_HOST=price$5')" = 'price$5' ]
}

@test "a value spliced into the app's flags may not carry whitespace or globs" {
    [ "$(print_env_from_file HELIX_LOG_LEVEL 'HELIX_LOG_LEVEL="info --splash-pid 1"')" = "" ]
    grep -q "HELIX_LOG_LEVEL may not contain whitespace" "$BATS_TEST_TMPDIR/parse.log"
    [ "$(print_env_from_file HELIX_DPI 'HELIX_DPI=1*')" = "" ]
    [ "$(print_env_from_file HELIX_LOG_LEVEL 'HELIX_LOG_LEVEL=debug')" = "debug" ]
}

@test "the log file must live under /tmp, /var/log or the install dir" {
    [ "$(print_env_from_file HELIX_LOG_FILE 'HELIX_LOG_FILE=/tmp/helixscreen.log')" = "/tmp/helixscreen.log" ]
    mkdir -p "$MOCK_INSTALL/logs"
    [ "$(print_env_from_file HELIX_LOG_FILE "HELIX_LOG_FILE=$MOCK_INSTALL/logs/helix.log")" = "$MOCK_INSTALL/logs/helix.log" ]
    [ "$(print_env_from_file HELIX_LOG_FILE 'HELIX_LOG_FILE=/etc/profile')" = "" ]
    grep -q "HELIX_LOG_FILE must be a \*.log file" "$BATS_TEST_TMPDIR/parse.log"
    [ "$(print_env_from_file HELIX_LOG_FILE 'HELIX_LOG_FILE=/tmp/../etc/x.log')" = "" ]
    [ "$(print_env_from_file HELIX_LOG_FILE 'HELIX_LOG_FILE=/etc/init.d/x.log')" = "" ]
}

@test "a log path through a symlinked directory is judged where it lands" {
    local target="/tmp/helix-bats-$$-linkdir"
    ln -s /etc "$target"
    [ "$(print_env_from_file HELIX_LOG_FILE "HELIX_LOG_FILE=$target/x.log")" = "" ]
    rm -f "$target"
}

# The log file value the launcher accepts when the env file asks for $1, with
# stat answered from the fake maps.
log_file_value() {
    printf 'HELIX_LOG_FILE=%s\n' "$1" > "$MOCK_INSTALL/config/helixscreen.env"
    env -u HELIX_LOG_FILE PATH="$BATS_TEST_TMPDIR/fakebin:$PATH" \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env HELIX_LOG_FILE \
        2> "$BATS_TEST_TMPDIR/parse.log"
}

@test "a log file in another user's /tmp directory, or with a second hard link, is refused" {
    # A web-owned /tmp/d could be swapped for a symlink after the check, and a
    # hard link shares its inode with a file elsewhere that root would append to.
    local d="/tmp/helix-bats-$$-logdir" conf="$MOCK_INSTALL/config/helixscreen.env" name dir_uid nlink want
    mkdir -p "$d"
    : > "$d/helix.log"
    make_fake_stat_map
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    while IFS='|' read -r name dir_uid nlink want; do
        printf '%s %s 755\n%s 0 644\n%s 0 644\n' "$d" "$dir_uid" "$d/helix.log" "$conf" > "$BATS_TEST_TMPDIR/statmap"
        printf '%s/helix.log %s\n' "$d" "$nlink" > "$BATS_TEST_TMPDIR/nlinkmap"
        got=$(log_file_value "$d/helix.log" </dev/null)
        [ "$got" = "${want:+$d/helix.log}" ] || { echo "row $name: got [$got]"; rm -rf "$d"; return 1; }
        [ -n "$want" ] || grep -q "HELIX_LOG_FILE must be" "$BATS_TEST_TMPDIR/parse.log" ||
            { echo "row $name: no reason"; rm -rf "$d"; return 1; }
    done <<'EOF'
directory owned by another user|1000|1|
second hard link|0|2|
root directory, single link|0|1|loads
EOF
    rm -rf "$d"
}

@test "settings inside their limits are exported as written" {
    local kv k
    while IFS= read -r kv; do
        k="${kv%%=*}"
        [ "$(print_env_from_file "$k" "$kv" </dev/null)" = "${kv#*=}" ] || { echo "$kv was not exported"; return 1; }
    done <<'EOF'
HELIX_ALSA_DEVICE=plughw:CARD=vc4hdmi,DEV=0
HELIX_ALSA_DEVICE=default
HELIX_PWM_SOUND=0:0
HELIX_PWM_SOUND=2:13
HELIX_NICE=5
HELIX_NICE=19
HELIX_REMOTE_SOCKET=/tmp/helix.sock
HELIX_REMOTE_SOCKET=/run/helix.sock
HELIX_IMAGE_CACHE_KB=2048
HELIX_IMAGE_CACHE_KB=65536
HELIX_BOOT_RESPAWN_MAX=0
HELIX_BOOT_RESPAWN_MAX=10
HELIX_BOOT_RESPAWN_WINDOW=300
HELIX_BOOT_RESPAWN_DELAY=0
HELIX_BOOT_RESPAWN_DELAY=60
HELIX_LOG_RING_LINES=500
HELIX_LOG_RING_LINES=100000
HELIX_TOUCH_CAL_DEBOUNCE=0
HELIX_TOUCH_CAL_DEBOUNCE=1
HELIX_OOM_SCORE_ADJ=0
HELIX_OOM_SCORE_ADJ=500
HELIX_OOM_SCORE_ADJ=1000
HELIX_SCREENSAVER_NOW=starfield
HELIX_EGL_PARTIAL_UPLOAD=0
HELIX_EGL_VSYNC=0
HELIX_EGL_XRGB=0
HELIX_FBDEV_VSYNC=1
HELIX_REFR_PERIOD_MS=16
HELIX_REFR_PERIOD_SCOPE=all
HELIX_LOOP_MIN_SLEEP_MS=1
HELIX_KEY_DEPTH=flat
HELIX_GLASS=0
HELIX_BED_MESH_2D=1
HELIX_HANG_THRESHOLD_SEC=120
HELIX_SCREENSAVER_LEVEL=1
HELIX_SCREENSAVER_BUDGET_PCT=5
HELIX_SCREENSAVER_REFR_PERIOD_MS=0
HELIX_PWM_MIN_NOTE_MS=30
HELIX_ALSA_KEEPALIVE=1
HELIX_TOUCH_MIN_X=500
HELIX_TOUCH_MAX_X=3580
HELIX_TOUCH_MIN_Y=3200
HELIX_TOUCH_MAX_Y=900
HELIX_DEBUG_TOUCHES=1
MALLOC_ARENA_MAX=4
EOF
}

@test "settings outside their limits are refused with the key named" {
    local kv k
    while IFS= read -r kv; do
        k="${kv%%=*}"
        [ "$(print_env_from_file "$k" "$kv" </dev/null)" = "" ] || { echo "$kv was exported"; return 1; }
        grep -q "$k" "$BATS_TEST_TMPDIR/parse.log" || { echo "$kv refused without a reason"; return 1; }
    done <<'EOF'
HELIX_ALSA_DEVICE=file:FILE='|touch /tmp/pwned'
HELIX_ALSA_DEVICE=hw:0|x
HELIX_PWM_SOUND=0
HELIX_PWM_SOUND=0:0:1
HELIX_PWM_SOUND=:0
HELIX_PWM_SOUND=0:
HELIX_PWM_SOUND=0:a
HELIX_NICE=-5
HELIX_NICE=20
HELIX_NICE=5x
HELIX_REMOTE_SOCKET=/etc/x.sock
HELIX_REMOTE_SOCKET=/tmp/../etc/x
HELIX_IMAGE_CACHE_KB=65537
HELIX_IMAGE_CACHE_KB=4194304
HELIX_IMAGE_CACHE_KB=2M
HELIX_BOOT_RESPAWN_MAX=11
HELIX_BOOT_RESPAWN_MAX=-1
HELIX_BOOT_RESPAWN_WINDOW=301
HELIX_BOOT_RESPAWN_DELAY=61
HELIX_BOOT_RESPAWN_DELAY=3s
HELIX_LOG_RING_LINES=0
HELIX_LOG_RING_LINES=100001
HELIX_LOG_RING_LINES=99999999999999999999
HELIX_TOUCH_CAL_DEBOUNCE=2
HELIX_TOUCH_CAL_DEBOUNCE=01
HELIX_OOM_SCORE_ADJ=-500
HELIX_OOM_SCORE_ADJ=1001
HELIX_OOM_SCORE_ADJ=050
EOF
}

@test "directory keys that steer where the app loads code from are refused" {
    local k
    for k in HELIX_DATA_DIR HELIX_CONFIG_DIR HELIX_CACHE_DIR HELIX_TMP_DIR; do
        [ "$(print_env_from_file "$k" "$k=/home/lava/printer_data/config/x")" = "" ] ||
            fail "$k was exported"
        grep -q "$k is not a setting" "$BATS_TEST_TMPDIR/parse.log"
    done
}

@test "every key the shipped env template names is on the allowlist" {
    # A template key the parse refuses is a setting users edit to no effect.
    local keys k missing=""
    keys=$(grep -oE '^#?[ ]?[A-Z][A-Z0-9_]*=' "$WORKTREE_ROOT/config/helixscreen.env" |
        sed 's/^#[ ]\{0,1\}//; s/=$//' | sort -u)
    [ -n "$keys" ] || fail "no keys extracted from the template"
    echo "$keys" | grep -qx HELIX_LOG_LEVEL || fail "extraction missed a known key"
    for k in $keys; do
        sh -c ". '$BATS_TEST_TMPDIR/env_parse.sh'; helix_env_key_allowed '$k'" ||
            missing="$missing $k"
    done
    [ -z "$missing" ] || fail "template keys the parse refuses:$missing"
}

# Keys docs/devel tells users to put in helixscreen.env: an
# `echo "KEY=..." >> .../helixscreen.env` line, or a KEY=value line in the
# block under a `# In helixscreen.env` comment (up to a blank line or fence).
devel_doc_env_keys() {
    find "$WORKTREE_ROOT/docs/devel" -name '*.md' -exec awk '
        /^```/ { inblk = 0; next }
        /^[ \t]*#[ \t]*In helixscreen\.env/ { inblk = 1; next }
        /^[ \t]*$/ { inblk = 0; next }
        /echo[ \t]+["'"'"']?[A-Z][A-Z0-9_]*=.*>>.*helixscreen\.env/ {
            s = $0; sub(/.*echo[ \t]+["'"'"']?/, "", s); sub(/=.*/, "", s); print s; next
        }
        inblk && /^[ \t]*(export[ \t]+)?[A-Z][A-Z0-9_]*=/ {
            s = $0; sub(/^[ \t]*(export[ \t]+)?/, "", s); sub(/=.*/, "", s); print s
        }' {} + | sort -u
}

@test "every env-file setting the docs name is on the allowlist" {
    # A documented setting the parse refuses is one users write to no effect.
    # docs/user names a setting as `NAME=value` or as the first cell of a
    # variable table (gcode macro names in JSON examples are neither);
    # docs/devel names one where it tells users to write it into the file.
    local user devel k missing=""
    user=$(grep -rhoE '(\b(HELIX|MOONRAKER|MALLOC)_[A-Z0-9_]*[A-Z0-9]=|^\| *`(HELIX|MOONRAKER|MALLOC)_[A-Z0-9_]*[A-Z0-9]`)' \
        "$WORKTREE_ROOT/docs/user" | sed 's/^| *`//; s/`$//; s/=$//' | sort -u)
    [ -n "$user" ] || fail "no keys extracted from docs/user"
    echo "$user" | grep -qx HELIX_TOUCH_MIN_X || fail "extraction missed a table key"
    echo "$user" | grep -qx HELIX_DPI || fail "extraction missed a NAME= key"
    devel=$(devel_doc_env_keys)
    echo "$devel" | grep -qx HELIX_TOUCH_CAL_DEBOUNCE || fail "extraction missed an echo >> key"
    echo "$devel" | grep -qx HELIX_BOOT_RESPAWN_MAX || fail "extraction missed an 'In helixscreen.env' key"
    for k in $user $devel; do
        sh -c ". '$BATS_TEST_TMPDIR/env_parse.sh'; helix_env_key_allowed '$k'" ||
            missing="$missing $k"
    done
    [ -z "$missing" ] || fail "documented settings the parse refuses:$missing"
}

@test "one pair of surrounding quotes is stripped and inner spaces are kept" {
    [ "$(print_env_from_file MOONRAKER_HOST 'MOONRAKER_HOST="two words"')" = "two words" ]
    [ "$(print_env_from_file MOONRAKER_HOST "MOONRAKER_HOST='single quoted'")" = "single quoted" ]
    [ "$(print_env_from_file MOONRAKER_HOST 'MOONRAKER_HOST="kept # hash" # note')" = "kept # hash" ]
    [ "$(print_env_from_file MOONRAKER_HOST 'MOONRAKER_HOST=bare value')" = "bare value" ]
}

@test "an unterminated quote is refused with a warning" {
    [ "$(print_env_from_file MOONRAKER_HOST 'MOONRAKER_HOST="open')" = "" ]
    grep -q "unterminated quote" "$BATS_TEST_TMPDIR/parse.log"
}

@test "LD_PRELOAD, PATH and other non-settings are refused, once per key" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    printf 'LD_PRELOAD=/tmp/evil.so\nLD_PRELOAD=/tmp/evil2.so\nPATH=/tmp/evil\nBASH_ENV=/tmp/x\nHELIX_FB_HTTP=/tmp/evil.py\n' \
        > "$MOCK_INSTALL/config/helixscreen.env"
    chmod 644 "$MOCK_INSTALL/config/helixscreen.env"
    run env -u LD_PRELOAD -u HELIX_FB_HTTP "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env LD_PRELOAD
    [ "$output" != "/tmp/evil.so" ]
    env -u LD_PRELOAD "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env PATH \
        > "$BATS_TEST_TMPDIR/path.out" 2> "$BATS_TEST_TMPDIR/refuse.log"
    [ "$(cat "$BATS_TEST_TMPDIR/path.out")" != "/tmp/evil" ]
    [ "$(grep -c 'LD_PRELOAD is not a setting' "$BATS_TEST_TMPDIR/refuse.log")" = "1" ]
    grep -q 'PATH is not a setting' "$BATS_TEST_TMPDIR/refuse.log"
    grep -q 'BASH_ENV is not a setting' "$BATS_TEST_TMPDIR/refuse.log"
    grep -q 'HELIX_FB_HTTP is not a setting' "$BATS_TEST_TMPDIR/refuse.log"
}

@test "a symlink chain into printer_data does not earn the directory owner's trust" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat_map
    make_u1_layout 0 755 1000
    # Re-aim the install link through a middle link.
    local real
    real=$(readlink -f "$MOCK_INSTALL/config/helixscreen.env")
    ln -s "$real" "$BATS_TEST_TMPDIR/middle.env"
    rm "$MOCK_INSTALL/config/helixscreen.env"
    ln -s "$BATS_TEST_TMPDIR/middle.env" "$MOCK_INSTALL/config/helixscreen.env"
    run_launcher_as_root
    [ "$(cat "$BATS_TEST_TMPDIR/value.out")" = "" ]
    grep -q "owned by uid 1000" "$BATS_TEST_TMPDIR/gate.log"
}

# Launcher -> app handoff (prestonbrown/helixscreen#1712)
#
# A refusal only the log knows about changes nothing for the user, so the
# launcher exports HELIX_ENV_FILE_REFUSED (kind|detail|expected|path) /
# HELIX_ENV_LINES_SKIPPED before it starts helix-screen. --print-env NAME
# observes exactly the value the app would read: the same parse runs, then the
# variable is printed - and the handoff variables are unset before the parse,
# so an ambient value cannot forge a refusal.

# What the app would read for NAME ($1); the rest are env assignments.
handed_off() {
    local name="$1"
    shift
    env -u MOONRAKER_HOST -u LD_PRELOAD "$@" \
        "$MOCK_INSTALL/bin/helix-launcher.sh" --print-env "$name" </dev/null 2>/dev/null
}

@test "refusals and skipped lines are handed to the app, and cannot be forged" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    make_fake_stat
    printf '#!/bin/sh\nexit 1\n' > "$BATS_TEST_TMPDIR/fakebin/chmod"
    chmod +x "$BATS_TEST_TMPDIR/fakebin/chmod"
    local conf="$MOCK_INSTALL/config/helixscreen.env" fake="PATH=$BATS_TEST_TMPDIR/fakebin:$PATH"
    local skipped="line 1:malformed line|LD_PRELOAD:not a setting this file may change|HELIX_NICE:must be 0-19 (a negative nice would let the UI starve Klipper)"

    printf 'MOONRAKER_HOST=never-loaded\n' > "$conf"
    [ "$(handed_off HELIX_ENV_FILE_REFUSED "$fake" FAKE_STAT_UID=12345)" = "owner|12345|root:root|$conf" ] ||
        { echo "owner refusal"; return 1; }
    [ "$(handed_off HELIX_ENV_LINES_SKIPPED "$fake" FAKE_STAT_UID=12345)" = "" ] ||
        { echo "owner refusal: lines skipped"; return 1; }
    [ "$(handed_off HELIX_ENV_FILE_REFUSED "$fake" FAKE_STAT_UID=0 FAKE_STAT_MODE=666)" = "mode|||$conf" ] ||
        { echo "mode refusal"; return 1; }

    printf 'nonsense without an equals sign\nLD_PRELOAD=/tmp/evil.so\nHELIX_NICE=31\nMOONRAKER_HOST=ok.local\n' > "$conf"
    [ "$(handed_off HELIX_ENV_LINES_SKIPPED)" = "$skipped" ] || { echo "skipped lines"; return 1; }
    [ "$(handed_off HELIX_ENV_FILE_REFUSED)" = "" ] || { echo "skipped lines: whole file refused"; return 1; }
    [ "$(handed_off MOONRAKER_HOST)" = "ok.local" ] || { echo "skipped lines: good key lost"; return 1; }

    printf 'MOONRAKER_HOST=clean.local\n' > "$conf"
    local name
    for name in HELIX_ENV_FILE_REFUSED HELIX_ENV_LINES_SKIPPED; do
        [ "$(handed_off "$name")" = "" ] || { echo "clean file: $name"; return 1; }
        [ "$(handed_off "$name" HELIX_ENV_FILE_REFUSED=spoofed HELIX_ENV_LINES_SKIPPED=spoofed)" = "" ] ||
            { echo "forged: $name"; return 1; }
    done

    # 12 entries are listed in full; from the 13th on a sentinel stands in, so
    # the app words the count as "at least 12" only then.
    local lines separators more got i
    while read -r lines separators more; do
        for ((i = 1; i <= lines; i++)); do echo "NOT_A_SETTING_$i=x"; done > "$conf"
        got=$(handed_off HELIX_ENV_LINES_SKIPPED)
        [ "$(tr -dc '|' <<<"$got" | wc -c)" = "$separators" ] || { echo "$lines lines: separators"; return 1; }
        [[ "$got" == *NOT_A_SETTING_12:* && "$got" != *NOT_A_SETTING_13:* ]] ||
            { echo "$lines lines: entries"; return 1; }
        [ "$(grep -c 'more skipped:' <<<"$got")" = "$more" ] || { echo "$lines lines: sentinel"; return 1; }
    done <<'EOF'
12 11 0
15 12 1
EOF
}

# MALLOC_ARENA_MAX on memory-constrained boards
#
# These extract the block from the shipped helix-launcher.sh, and fail loudly
# when the extraction finds nothing (assert_extracted).

# The arena block and the MemTotal reader it calls, out of the launcher.
extract_arena_block() {
    {
        awk '/^helix_mem_total_kb\(\)/,/^}/' "$LAUNCHER"
        awk '/^# Cap glibc.s per-thread malloc arenas/{f=1} f{print} f&&/^fi$/{exit}' "$LAUNCHER"
    } > "$BATS_TEST_TMPDIR/arena_block.sh"
}

# Pull the arena block out of the launcher and eval it with a fake meminfo.
# Args: $1 = MemTotal in kB to report. Echoes the resulting MALLOC_ARENA_MAX
# (empty when the block left it unset).
run_arena_block() {
    local mem_kb="$1"
    local meminfo="$BATS_TEST_TMPDIR/meminfo"

    printf 'MemTotal:       %s kB\nMemFree:         10000 kB\n' "$mem_kb" > "$meminfo"

    extract_arena_block

    HELIX_MEMINFO_FILE="$meminfo" sh -c "
        set -e
        . '$BATS_TEST_TMPDIR/arena_block.sh'
        echo \"\${MALLOC_ARENA_MAX:-}\"
    "
}

# Guard: if the block ever stops being extractable, every test below would
# silently pass against an empty file. Fail instead.
assert_extracted() {
    [ -s "$BATS_TEST_TMPDIR/arena_block.sh" ]
    grep -q "MALLOC_ARENA_MAX" "$BATS_TEST_TMPDIR/arena_block.sh"
}

@test "arena cap: one arena under 256 MB, two under 512 MB, glibc's default above" {
    local mem want got
    while read -r mem want; do
        got=$(run_arena_block "$mem" </dev/null)
        assert_extracted
        [ "${got:-unset}" = "$want" ] || { echo "$mem kB: [${got:-unset}], want $want"; return 1; }
    done <<'EOF'
114656 1
262143 1
262144 2
499952 2
524287 2
524288 unset
985000 unset
EOF
}

@test "arena cap: an existing user value always wins" {
    local meminfo="$BATS_TEST_TMPDIR/meminfo"
    printf 'MemTotal:       114656 kB\n' > "$meminfo"
    extract_arena_block
    assert_extracted

    # A user who set 8 in helixscreen.env on a constrained board keeps 8.
    result=$(HELIX_MEMINFO_FILE="$meminfo" MALLOC_ARENA_MAX=8 sh -c "
        set -e
        . '$BATS_TEST_TMPDIR/arena_block.sh'
        echo \"\$MALLOC_ARENA_MAX\"
    ")
    [ "$result" = "8" ]
}

@test "arena cap: unreadable or garbage meminfo leaves the default and survives set -e" {
    extract_arena_block
    assert_extracted
    printf 'MemTotal:       not-a-number kB\n' > "$BATS_TEST_TMPDIR/garbage"
    local meminfo
    for meminfo in "$BATS_TEST_TMPDIR/no-such-meminfo" "$BATS_TEST_TMPDIR/garbage"; do
        run sh -c "
            set -e
            HELIX_MEMINFO_FILE='$meminfo'
            . '$BATS_TEST_TMPDIR/arena_block.sh'
            echo \"exit-ok:\${MALLOC_ARENA_MAX:-unset}\"
        "
        [ "$status" -eq 0 ] && [ "$output" = "exit-ok:unset" ] || { echo "$meminfo: $status $output"; return 1; }
    done
}

# AD5X heap-diag predicate — ZMOD or Forge-X
#
# Same extraction as the arena block: the real block out of
# helix-launcher.sh. The arch comes from a fake uname on PATH (the block calls uname
# itself); the layout probes resolve under HELIX_AD5X_PROBE_ROOT pointing at a
# sandbox fake root — these tests must never create /ZMOD or /usr/prog on the
# build host. Pinned to the SAME truth table as the C++ predicate
# helix::flashforge_mod_tree() (tests/unit/test_platform_info.cpp).

# Echo the resulting MALLOC_CHECK_ (empty when the block left it unset) for a
# given fake uname -m and sandbox rootfs layout.
run_heap_block() {
    local fake_arch="$1" root="$2"
    local fakebin="$BATS_TEST_TMPDIR/fakebin"
    mkdir -p "$fakebin"
    printf '#!/bin/sh\ncase "$1" in -m) echo "%s";; -r) echo "5.10.99-helix";; *) echo Linux;; esac\n' \
        "$fake_arch" > "$fakebin/uname"
    chmod +x "$fakebin/uname"

    awk '/^# Heap-corruption diagnostics/{f=1} f{print} f&&/^unset _arch _kernel _enable_heap_diag$/{exit}' \
        "$LAUNCHER" > "$BATS_TEST_TMPDIR/heap_block.sh"

    PATH="$fakebin:$PATH" HELIX_AD5X_PROBE_ROOT="$root" sh -c "
        set -e
        . '$BATS_TEST_TMPDIR/heap_block.sh'
        echo \"\${MALLOC_CHECK_:-}\"
    "
}

# Guard: if the block ever stops being extractable, every test below would
# silently pass against an empty file. Fail instead.
assert_heap_extracted() {
    [ -s "$BATS_TEST_TMPDIR/heap_block.sh" ]
    grep -q "MALLOC_CHECK_" "$BATS_TEST_TMPDIR/heap_block.sh"
    grep -q "_arch" "$BATS_TEST_TMPDIR/heap_block.sh"
}

@test "heap diag: on for a ZMOD or Forge-X layout on mips, off otherwise" {
    local arch marker want got root n=0
    while read -r arch marker want; do
        n=$((n + 1))
        root="$BATS_TEST_TMPDIR/root$n"
        mkdir -p "$root"
        case "$marker" in
            -) ;;
            */) mkdir -p "$root/$marker" ;;
            *) mkdir -p "$(dirname "$root/$marker")" && touch "$root/$marker" ;;
        esac
        got=$(run_heap_block "$arch" "$root" </dev/null)
        assert_heap_extracted
        [ "${got:-unset}" = "$want" ] || { echo "$arch $marker: [${got:-unset}], want $want"; return 1; }
    done <<'EOF'
mips usr/prog/ 3
mips ZMOD 3
mips opt/config/mod/.shell/platform.sh 3
mips usr/data/config/mod/.shell/platform.sh 3
mips opt/config/mod/.shell/common.sh 3
mips usr/data/config/mod/.shell/common.sh 3
mips - unset
x86_64 opt/config/mod/.shell/platform.sh unset
EOF
}
