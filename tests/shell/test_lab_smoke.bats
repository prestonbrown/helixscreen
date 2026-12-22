#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

moonraker_says() {
    printf '#!/usr/bin/env bash\necho "$*" >>"$FAKE_CALLS.curl"\nprintf %%s %q\n' "{\"result\": {\"status\": {\"print_stats\": {\"state\": \"$1\"}}}}" >"$BATS_TEST_TMPDIR/curl"
    chmod +x "$BATS_TEST_TMPDIR/curl"
    case ":$PATH:" in *":$BATS_TEST_TMPDIR:"*) ;; *) PATH="$BATS_TEST_TMPDIR:$PATH" ;; esac
}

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
  status)
    # FAKE_KLIPPY: klippy_state per status call, in order; the last one repeats.
    echo x >>"$FAKE_CALLS.status"; n=$(wc -l <"$FAKE_CALLS.status")
    k=$(echo ${FAKE_KLIPPY-0} | awk -v n="$n" '{ print (n <= NF) ? $n : $NF }')
    printf '{"connection_state":%s,"klippy_state":%s,"panel":"home"}\n' "${FAKE_CONN-2}" "$k" ;;
  navigate) [ "$2" = "${FAKE_FAIL_PANEL-}" ] && exit 1; echo "$2" >"$STATE"; rm -f "$OV"; echo '{}' ;;
  get) printf '{"name":"print_state","type":"STRING","value":"%s"}\n' "$(cat "$FAKE_CALLS.printstate" 2>/dev/null || echo standby)" ;;
  click)
    # FAKE_HIDDEN: an opener this device hides; FAKE_BOX_HIDDEN: one inside a hidden container;
    # FAKE_ABSENT: one not in the tree; FAKE_REFUSED: a visible one the click refuses.
    case " ${FAKE_HIDDEN-} ${FAKE_BOX_HIDDEN-} ${FAKE_ABSENT-} " in
      *" $2 "*) echo "Error: Widget not found: $2" >&2; exit 1 ;;
    esac
    [ "$2" = "${FAKE_REFUSED-}" ] && { echo "Error: Widget '$2' is disabled - a real tap would not reach it." >&2; exit 1; }
    touch "$OV"; [ -n "${FAKE_MODAL_AFTER_CLICK-}" ] && touch "$FAKE_CALLS.modal"; echo '{}' ;;
  state)
    case " ${FAKE_HIDDEN-} " in *" $2 "*)
      printf '{"flags":{"hidden":false},"path":"x/%s/ctl","target":{"flags":{"hidden":true},"path":"x/%s"}}\n' "$2" "$2"; exit 0 ;; esac
    case " ${FAKE_BOX_HIDDEN-} " in *" $2 "*)
      printf '{"flags":{"hidden":false},"path":"x/%s"}\n' "$2"; exit 0 ;; esac
    echo "Error: Widget not found: $2" >&2; exit 1 ;;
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
    # Readiness is polled in rounds of LAB_READY_POLL seconds; none of them waits here.
    export LAB_READY_POLL=0
    # The app's config names one Moonraker, and a stub curl answers for it: idle by default.
    export HELIX_CONFIG_DIR="$BATS_TEST_TMPDIR/cfg"
    mkdir -p "$HELIX_CONFIG_DIR"
    printf '{"printers":{"default":{"moonraker_host":"printer.invalid","moonraker_port":7125}}}\n' \
        >"$HELIX_CONFIG_DIR/settings.json"
    moonraker_says standby
    : >"$CALLS"
}

@test "a verb outside the allowlist is refused with status 64" {
    for verb in gcode home heat move print cancel set_value set_text shutdown; do
        run "$SMOKE" --check-verb "$verb"
        [ "$status" -eq 64 ]
        contains "refused ctl verb '$verb'" "$output"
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

@test "a printing printer stops the walk before any step, with exit 3" {
    echo printing >"$CALLS.printstate"
    moonraker_says printing
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "printer is not idle: app print_state=printing" "$output"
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

@test "app says complete, Moonraker says printing: refused as a disagreement naming both" {
    echo complete >"$CALLS.printstate"
    moonraker_says printing
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "app and Moonraker disagree: app print_state=complete, Moonraker print_stats.state=printing" "$output"
    ! grep -Eq '^(navigate|click|reset) ' "$CALLS"
}

@test "app says printing, Moonraker says standby: refused as a disagreement" {
    echo printing >"$CALLS.printstate"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "app and Moonraker disagree" "$output"
}

@test "an unreachable Moonraker refuses the walk" {
    printf '#!/usr/bin/env bash\nexit 7\n' >"$BATS_TEST_TMPDIR/curl"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "Moonraker print_stats.state=unreadable" "$output"
    ! grep -Eq '^(navigate|click|reset) ' "$CALLS"
}

@test "Moonraker starting a print mid-walk stops it before the next click" {
    cat >"$BATS_TEST_TMPDIR/curl" <<'SH'
#!/usr/bin/env bash
n=$(wc -l <"$FAKE_CALLS.curl" 2>/dev/null || echo 0)
echo x >>"$FAKE_CALLS.curl"
if [ "$n" -ge 10 ]; then s=printing; else s=standby; fi
printf '{"result":{"status":{"print_stats":{"state":"%s"}}}}' "$s"
SH
    chmod +x "$BATS_TEST_TMPDIR/curl"
    run "$SMOKE" --bin "$FAKE" --out "$OUT" /s
    [ "$status" -eq 3 ]
    contains "Moonraker print_stats.state=printing" "$output"
}

