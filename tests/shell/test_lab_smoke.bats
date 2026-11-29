#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

setup() {
    load helpers
    SMOKE="$BATS_TEST_DIRNAME/../../scripts/lab-smoke.sh"
    CALLS="$BATS_TEST_TMPDIR/calls"
    OUT="$BATS_TEST_TMPDIR/out"
    # A stand-in client: logs every call, answers like a healthy instance on the panel last
    # navigated to. FAKE_FAIL_PANEL makes `navigate <that panel>` fail.
    FAKE="$BATS_TEST_TMPDIR/helix-screen"
    cat >"$FAKE" <<'SH'
#!/usr/bin/env bash
shift; [ "$1" = --json ] && shift; shift; shift   # ctl --json -s <sock>
echo "$*" >>"$FAKE_CALLS"
STATE="$FAKE_CALLS.panel"
OV="$FAKE_CALLS.overlay"
case "$1" in
  ping) echo pong ;;
  status) printf '{"connection_state":%s,"klippy_state":0,"panel":"home"}\n' "${FAKE_CONN-2}" ;;
  navigate) [ "$2" = "${FAKE_FAIL_PANEL-}" ] && exit 1; echo "$2" >"$STATE"; rm -f "$OV"; echo '{}' ;;
  get) printf '{"name":"print_state","type":"STRING","value":"%s"}\n' "$(cat "$FAKE_CALLS.printstate" 2>/dev/null || echo standby)" ;;
  click) touch "$OV"; [ -n "${FAKE_MODAL_AFTER_CLICK-}" ] && touch "$FAKE_CALLS.modal"; echo '{}' ;;
  reset) rm -f "$OV"; rm -f "$FAKE_CALLS.modal"; echo home >"$STATE"; echo '{}' ;;
  current)
    if [ -e "$OV" ]; then o='["some_overlay"]'; else o='[]'; fi
    printf '{"overlays":%s,"panel":"%s"}\n' "$o" "$(cat "$STATE")" ;;
  ls)
    if [ -e "$FAKE_CALLS.modal" ]; then top=s/5
    elif [ -e "$OV" ]; then top=s/some_overlay
    else top=s/app_layout_0; fi
    printf '{"topmost_layer":"%s","widgets":[{"name":"x"}]}\n' "$top" ;;
  screenshot) echo png >"$2"; echo '{}' ;;
  *) echo '{}' ;;
esac
SH
    chmod +x "$FAKE"
    export FAKE_CALLS="$CALLS"
    : >"$CALLS"
}

@test "a verb outside the allowlist is refused with status 64" {
    for verb in gcode home heat move print cancel set_value set_text shutdown; do
        run "$SMOKE" --check-verb "$verb"
        [ "$status" -eq 64 ]
        contains "refused ctl verb '$verb'" "$output"
    done
}

@test "read-only verbs pass the allowlist" {
    for verb in ping status current ls text geom screenshot navigate go_back; do
        run "$SMOKE" --check-verb "$verb"
        [ "$status" -eq 0 ]
    done
}

@test "click is allowed only on an overlay opener" {
    run "$SMOKE" --check-verb click btn_motion
    [ "$status" -eq 0 ]
    run "$SMOKE" --check-verb click btn_home_all
    [ "$status" -eq 64 ]
    contains "refused click target 'btn_home_all'" "$output"
}

@test "lab_ctl never reaches the client for a refused verb" {
    source "$SMOKE"
    LAB_BIN="$FAKE"; LAB_SOCKET=/s
    run lab_ctl gcode "G28"
    [ "$status" -eq 64 ]
    [ ! -s "$CALLS" ]
}

@test "no socket argument is a usage error, not a pass" {
    run "$SMOKE" --out "$OUT"
    [ "$status" -eq 2 ]
    contains "expected exactly one socket path" "$output"
}

@test "an unknown option is a usage error" {
    run "$SMOKE" --nope /s
    [ "$status" -eq 2 ]
}

@test "no server at the socket is status 2" {
    cat >"$FAKE" <<'SH'
#!/usr/bin/env bash
exit 1
SH
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 2 ]
    contains "no ctl server answered" "$output"
}

@test "a healthy walk passes, covers every panel and sends only allowlisted calls" {
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 0 ]
    for p in home controls filament settings advanced print-select; do
        grep -q "^$p	PASS" "$OUT/summary.tsv"
        [ -s "$OUT/$p.png" ]
    done
    grep -q "^controls-btn_motion	PASS" "$OUT/summary.tsv"
    ! grep -Eq '^(gcode|home|heat|move|print|cancel|set_value|shutdown) ' "$CALLS"
}

@test "the first failure is named and the walk still covers the rest" {
    FAKE_FAIL_PANEL=filament run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 1 ]
    contains "FIRST FAILURE: filament" "$output"
    grep -q "^filament	FAIL" "$OUT/summary.tsv"
    grep -q "^settings	PASS" "$OUT/summary.tsv"
}

@test "a panel that is not the one navigated to fails" {
    sed -i 's|printf .{"overlays":%s,"panel":"%s"}.*|printf "{\\"overlays\\":[],\\"panel\\":\\"home\\"}\\n" ;;|' "$FAKE"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -ne 0 ]
    contains "FIRST FAILURE: controls" "$output"
}

@test "a disconnected printer fails the instance check" {
    FAKE_CONN=0 run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 1 ]
    contains "FIRST FAILURE: instance" "$output"
}

@test "an overlay that does not open fails its step" {
    sed -i 's|click) touch "$OV";|click) :;|' "$FAKE"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 1 ]
    contains "FIRST FAILURE: controls-btn_motion: the overlay did not open" "$output"
}

@test "a printing printer stops the walk before any step, with exit 3" {
    echo printing >"$CALLS.printstate"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "printer is not idle (print_state=printing)" "$output"
    ! grep -Eq '^(navigate|click|reset) ' "$CALLS"
}

@test "an unreadable print state counts as not idle" {
    echo "" >"$CALLS.printstate"
    sed -i 's|get) printf .*|get) echo oops; exit 1 ;;|' "$FAKE"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "print_state=unreadable" "$output"
}

@test "a print that starts mid-walk stops the walk at the next step" {
    cat >"$BATS_TEST_TMPDIR/flip" <<'SH'
#!/usr/bin/env bash
# start "printing" once the fake has seen its 12th call
[ "$(wc -l <"$FAKE_CALLS")" -ge 12 ] && echo printing >"$FAKE_CALLS.printstate"
SH
    sed -i "s|^echo \"\$\*\" >>\"\$FAKE_CALLS\"|&; bash $BATS_TEST_TMPDIR/flip|" "$FAKE"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "walk aborted" "$output"
    ! grep -q "^settings	" "$OUT/summary.tsv"
}

@test "a modal the walk did not open is reported and never cleared" {
    FAKE_MODAL_AFTER_CLICK=1 run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 4 ]
    contains "a modal the walk did not open is on screen" "$output"
    ! grep -q '^reset' "$CALLS"
}

moonraker_says() {
    printf '#!/usr/bin/env bash\nprintf %%s %q\n' "{\"result\": {\"status\": {\"print_stats\": {\"state\": \"$1\"}}}}" >"$BATS_TEST_TMPDIR/curl"
    chmod +x "$BATS_TEST_TMPDIR/curl"
    PATH="$BATS_TEST_TMPDIR:$PATH"
}

@test "Moonraker reporting a print stops the walk even when the app says standby" {
    moonraker_says printing
    run "$SMOKE" --bin "$FAKE" --out "$OUT" --moonraker http://printer.invalid:7125 /s
    [ "$status" -eq 3 ]
    contains "Moonraker print_stats.state=printing" "$output"
    ! grep -Eq '^(navigate|click|reset) ' "$CALLS"
}

@test "an unreachable Moonraker counts as not idle" {
    printf '#!/usr/bin/env bash\nexit 7\n' >"$BATS_TEST_TMPDIR/curl"
    chmod +x "$BATS_TEST_TMPDIR/curl"
    PATH="$BATS_TEST_TMPDIR:$PATH" run "$SMOKE" --bin "$FAKE" --out "$OUT" --moonraker http://printer.invalid:7125 /s
    [ "$status" -eq 3 ]
    contains "print_stats.state=unreadable" "$output"
}

@test "both idle lets the walk run" {
    moonraker_says standby
    run "$SMOKE" --bin "$FAKE" --out "$OUT" --moonraker http://printer.invalid:7125 /s
    [ "$status" -eq 0 ]
}

@test "a non-http Moonraker value is a usage error" {
    run "$SMOKE" --bin "$FAKE" --out "$OUT" --moonraker printer.invalid /s
    [ "$status" -eq 2 ]
}
