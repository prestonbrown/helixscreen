#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The helixscreen.service ExecStartPre that lets the service user open its VT
# (#955): group write on /dev/tty0 and the foreground VT, other untouched, and
# startup goes on whatever the step hits.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
UNIT="$WORKTREE_ROOT/config/helixscreen.service"

setup() {
    load helpers
    DEV="$BATS_TEST_TMPDIR/dev"
    BIN="$BATS_TEST_TMPDIR/bin"
    mkdir -p "$DEV" "$BIN"
    for n in 0 1 2; do
        : > "$DEV/tty$n"
        chmod 600 "$DEV/tty$n"
    done
}

# fgconsole stand-in: prints $1 and exits $2.
fake_fgconsole() {
    printf '#!/bin/sh\nprintf "%%s\\n" "%s"\nexit %s\n' "$1" "$2" > "$BIN/fgconsole"
    chmod +x "$BIN/fgconsole"
}

# The unit's own command, with systemd's $$ unescaped, /dev/tty pointed at this
# test's stand-ins, and the group swapped for one the test user may set.
run_vt_access_step() {
    local line cmd
    line=$(grep '^ExecStartPre=+/bin/sh -c .*fgconsole' "$UNIT")
    [ -n "$line" ]
    cmd=${line#"ExecStartPre=+/bin/sh -c '"}
    cmd=${cmd%"'"}
    cmd=$(printf '%s' "$cmd" | sed -e 's/\$\$/$/g' -e "s#/dev/tty#$DEV/tty#g" \
        -e "s#chgrp tty#chgrp $(id -gn)#")
    PATH="$BIN:$PATH" run /bin/sh -c "$cmd"
}

mode_of() {
    stat -c %a "$1"
}

@test "service: tty0 and the foreground VT get group write, other gets nothing" {
    fake_fgconsole 2 0
    run_vt_access_step
    [ "$status" -eq 0 ]
    [ "$(mode_of "$DEV/tty0")" = "620" ]
    [ "$(mode_of "$DEV/tty2")" = "620" ]
    [ "$(mode_of "$DEV/tty1")" = "600" ]
    [[ "$output" == *"$DEV/tty2 is group-writable"* ]]
}

@test "service: fgconsole failing, or printing no number, falls back to tty1" {
    local says rc
    while IFS='|' read -r says rc; do
        chmod 600 "$DEV/tty1" "$DEV/tty2"
        fake_fgconsole "$says" "$rc"
        run_vt_access_step
        [ "$status" -eq 0 ] && [ "$(mode_of "$DEV/tty1")" = "620" ] && [ "$(mode_of "$DEV/tty2")" = "600" ] ||
            { echo "row: '$says' $rc"; return 1; }
    done <<'ROWS'
|1
Couldn't get a file descriptor referring to the console|0
ROWS
}

@test "service: a refused change is logged and startup goes on" {
    fake_fgconsole 1 0
    printf '#!/bin/sh\nexit 1\n' > "$BIN/chgrp"
    chmod +x "$BIN/chgrp"
    run_vt_access_step
    [ "$status" -eq 0 ]
    [ "$(mode_of "$DEV/tty0")" = "600" ]
    [[ "$output" == *"could not make $DEV/tty0 group-writable"* ]]
}
