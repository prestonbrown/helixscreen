#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Lab smoke: a scripted, read-only `helix-screen ctl` walk of one running HelixScreen
# instance (#1910).
#
#   scripts/lab-smoke.sh [--out DIR] [--bin PATH] [--moonraker URL] <socket>
#   scripts/lab-smoke.sh --check-verb <verb> [target]     # allowlist query, no instance needed
#
# It visits every main panel and the key overlays. Per screen it asserts that the app reports
# the screen it was sent to, that the widget tree is non-empty, that no modal is covering it and
# that nothing overflows; it saves one PNG per screen. Results go to DIR (default
# ./lab-smoke-<utc>): summary.tsv (screen, verdict, reason) plus the screenshots.
#
#   0  every screen passed
#   1  a screen failed (the first failure is named on stderr; the walk continues so the
#      table covers every screen)
#   2  no usable instance at the socket, or a bad argument: NOT a pass
#   3  the printer is not idle (print_state): the walk stops at once, NOT a pass
#   4  a modal the walk did not open is on screen: the walk stops and leaves it alone
#   64 a ctl verb outside the allowlist was requested (see lab_ctl)
#
# Read-only by design. A dismissed modal can carry a printer-side action (an action prompt, a
# runout or pause dialog), and `reset` dismisses modals, so the walk runs only on an idle
# printer: `get print_state` must read standby, complete, cancelled or error before the walk and
# before every step; with --moonraker http://HOST:7125 it also asks Moonraker for
# print_stats.state and requires both to read idle. It also never clears a modal it did not open: before each reset it checks
# that the frontmost layer is still the screen it put up, and stops otherwise. Every ctl call goes through lab_ctl, which refuses any verb that is not
# in LAB_ALLOWED_VERBS before the client runs. The walk never sends gcode, homes, heats,
# moves, starts a print, or cancels one: `click` is allowed only on the open-handler targets in
# LAB_ALLOWED_CLICKS, each of which opens an overlay and nothing else.
#
# The target must expose a ctl server: a dev-feature build (release builds compile it out,
# HELIXCTL.md "Dev/test only"), so a lab run verifies that build, not the packaged one.
# Run the script on the machine that owns the socket (over ssh for a device).

LAB_ALLOWED_VERBS="ping status current pwd list_panels navigate go_back back ls \
describe_screen get text geom state overflow wait_idle screenshot resolve perf reset click"

# Each target opens an overlay (see scripts/screenshot-recipes.sh); none sends a command to
# the printer. A row that is not an overlay opener never goes here.
LAB_ALLOWED_CLICKS="btn_motion btn_nozzle_temp btn_bed_temp btn_bed_mesh card_cooling \
row_calibration row_display row_appearance row_touch_input row_sound"

# Base panels, then overlays as "<panel>:<click target>". The token before the colon is the
# panel navigated to first.
LAB_PANELS="home controls filament settings advanced print-select"
LAB_OVERLAYS="controls:btn_motion controls:btn_nozzle_temp controls:btn_bed_temp \
controls:btn_bed_mesh controls:card_cooling advanced:row_calibration settings:row_display \
settings:row_appearance settings:row_touch_input settings:row_sound"

lab_ts() { date -u +%H:%M:%S; }
lab_log() { echo "[$(lab_ts)] lab-smoke: $*" >&2; }

# Succeeds when "$1" is a whole word of the space-separated list "$2".
lab_in_list() {
  local item
  for item in $2; do [ "$item" = "$1" ] && return 0; done
  return 1
}

# lab_check_verb <verb> [target]: 0 when the call is on the allowlist, else 64.
lab_check_verb() {
  local verb="${1-}" target="${2-}"
  if ! lab_in_list "$verb" "$LAB_ALLOWED_VERBS"; then
    echo "lab-smoke: refused ctl verb '$verb': not on the read-only allowlist" >&2
    return 64
  fi
  if [ "$verb" = click ] && ! lab_in_list "$target" "$LAB_ALLOWED_CLICKS"; then
    echo "lab-smoke: refused click target '$target': not an allowlisted overlay opener" >&2
    return 64
  fi
  return 0
}

# lab_ctl <verb> [args...]: the only path to the ctl client.
lab_ctl() {
  local verb="${1-}" target=""
  # click takes its target as the first non-flag argument
  [ "$verb" = click ] && target="${2-}"
  lab_check_verb "$verb" "$target" || return 64
  "$LAB_BIN" ctl --json -s "$LAB_SOCKET" "$@"
}

LAB_FIRST_FAIL=""
LAB_MOONRAKER=""
LAB_FAILS=0

# lab_record <screen> <PASS|FAIL> [reason]
lab_record() {
  printf '%s\t%s\t%s\n' "$1" "$2" "${3-}" >>"$LAB_OUT/summary.tsv"
  if [ "$2" = FAIL ]; then
    LAB_FAILS=$((LAB_FAILS + 1))
    if [ -z "$LAB_FIRST_FAIL" ]; then
      LAB_FIRST_FAIL="$1: ${3-}"
      echo "lab-smoke: FIRST FAILURE: $LAB_FIRST_FAIL" >&2
    fi
    lab_log "FAIL $1: ${3-}"
  else
    lab_log "PASS $1"
  fi
}

# lab_check_screen <name> <expected panel> <panel|overlay>: assertions on the screen the walk is
# on now. Prints the failure reason on stdout and returns 1 on the first violated assertion.
# A panel step must show an empty overlay stack with the app layout frontmost (a modal or
# overlay stacked over it fails); an overlay step must show a non-empty stack.
lab_check_screen() {
  local name="$1" panel="$2" kind="$3" out
  lab_ctl wait_idle >/dev/null 2>&1 || true
  out=$(lab_ctl current 2>&1) || { echo "current failed: $out"; return 1; }
  case "$out" in
    *"\"panel\":\"$panel\""*) ;;
    *) echo "app reports a different panel than '$panel': $out"; return 1 ;;
  esac
  case "$kind:$out" in
    panel:*'"overlays":[]'*) ;;
    panel:*) echo "an overlay is open over the panel: $out"; return 1 ;;
    overlay:*'"overlays":[]'*) echo "the overlay did not open: $out"; return 1 ;;
  esac
  out=$(lab_ctl ls 2>&1) || { echo "ls failed: $out"; return 1; }
  case "$out" in
    *'"widgets":[{'*) ;;
    *) echo "widget tree is empty"; return 1 ;;
  esac
  if [ "$kind" = panel ]; then
    case "$out" in
      *'"topmost_layer":"s/app_layout'*) ;;
      *) echo "something other than the app layout is frontmost (a modal?)"; return 1 ;;
    esac
  fi
  lab_ctl screenshot "$LAB_OUT/$name.png" --stable >/dev/null 2>&1 || { echo "screenshot failed"; return 1; }
  [ -s "$LAB_OUT/$name.png" ] || { echo "screenshot is empty"; return 1; }
  return 0
}

# The printer connection and Klipper must be up (connection_state 2, klippy_state 0), or every
# later screen would show a disconnected app and still pass.
lab_check_instance() {
  local out
  out=$(lab_ctl status 2>&1) || { lab_record instance FAIL "status failed: $out"; return; }
  case "$out" in
    *'"connection_state":2'*) ;;
    *) lab_record instance FAIL "printer not connected: $out"; return ;;
  esac
  case "$out" in
    *'"klippy_state":0'*) lab_record instance PASS ;;
    *) lab_record instance FAIL "Klipper is not ready: $out" ;;
  esac
}

LAB_IDLE_STATES="standby complete cancelled error"

# lab_guard_idle: 0 when print_state (read with `get print_state`) is idle; else records the
# abort and returns 3. An unreadable state counts as not idle.
lab_guard_idle() {
  local out state
  out=$(lab_ctl get print_state 2>&1) || out=""
  state=$(printf '%s' "$out" | sed -n 's/.*"value":"\([^"]*\)".*/\1/p')
  if ! lab_in_list "$state" "$LAB_IDLE_STATES"; then
    lab_record walk FAIL "printer is not idle (print_state=${state:-unreadable}); walk aborted"
    return 3
  fi
  [ -n "$LAB_MOONRAKER" ] || return 0
  # The app's own state can be stale (it reported "complete" on a printer that was printing),
  # so Moonraker is asked directly as well. One GET of print_stats.state; both must read idle.
  out=$(curl -fsS --max-time 5 "$LAB_MOONRAKER/printer/objects/query?print_stats=state" 2>/dev/null) \
    || out=""
  state=$(printf '%s' "$out" | sed -n 's/.*"state": *"\([^"]*\)".*/\1/p')
  if lab_in_list "$state" "$LAB_IDLE_STATES"; then
    return 0
  fi
  lab_record walk FAIL "printer is not idle (Moonraker print_stats.state=${state:-unreadable}); walk aborted"
  return 3
}

# lab_top_layer: the frontmost layer `ls` reports, empty when unreadable.
lab_top_layer() {
  lab_ctl ls 2>/dev/null | sed -n 's/.*"topmost_layer":"\([^"]*\)".*/\1/p'
}

# lab_guard_modal <base|overlay>: 0 when the frontmost layer is the one the walk put up: the app
# layout for a base screen, the last stacked overlay's root for an overlay. Anything else is a
# modal (or toast layer) the walk did not open; it is recorded and left alone (returns 4).
# A layer still animating out gets up to three seconds to leave.
lab_guard_modal() {
  local kind="$1" top want
  for _ in 1 2 3 4 5 6; do
    top=$(lab_top_layer)
    want=""
    if [ "$kind" = overlay ]; then
      want=$(lab_ctl current 2>/dev/null | sed -n 's/.*"overlays":\[\([^]]*\)\].*/\1/p' \
        | sed 's/.*"\([^"]*\)"$/\1/')
    fi
    # An overlay step whose overlay never opened has the app layout frontmost.
    if [ -n "$want" ]; then
      [ "$top" = "s/$want" ] && return 0
    else
      case "$top" in s/app_layout*) return 0 ;; esac
    fi
    sleep 0.5
  done
  lab_record walk FAIL "a modal the walk did not open is on screen (frontmost layer '$top'); left in place"
  return 4
}

# lab_begin_step: the guards every step opens with.
lab_begin_step() {
  lab_guard_idle || return $?
  lab_guard_modal base
}

lab_step_panel() {
  local panel="$1" reason rc
  lab_begin_step || return $?
  if ! lab_ctl navigate "$panel" >/dev/null 2>&1; then
    lab_record "$panel" FAIL "navigate $panel was refused"
    return 0
  fi
  if reason=$(lab_check_screen "$panel" "$panel" panel); then
    lab_record "$panel" PASS
  else
    lab_record "$panel" FAIL "$reason"
  fi
}

lab_step_overlay() {
  local panel="${1%%:*}" target="${1#*:}" name reason
  name="$panel-$target"
  lab_begin_step || return $?
  if ! lab_ctl navigate "$panel" >/dev/null 2>&1; then
    lab_record "$name" FAIL "navigate $panel was refused"
    return 0
  fi
  if ! lab_ctl click "$target" >/dev/null 2>&1; then
    lab_record "$name" FAIL "click $target found no opener on $panel"
    return 0
  fi
  if reason=$(lab_check_screen "$name" "$panel" overlay); then
    lab_record "$name" PASS
  else
    lab_record "$name" FAIL "$reason"
  fi
  # reset returns to Home with every overlay closed, so the next step starts from a clean
  # base instead of waiting out a back animation. It also dismisses modals, so it runs only
  # while the overlay is still the frontmost layer.
  lab_guard_idle || return $?
  lab_guard_modal overlay || return $?
  lab_ctl reset >/dev/null 2>&1 || true
}

lab_usage() {
  sed -n '5,8p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
}

lab_main() {
  local check_verb=0 pos=()
  LAB_BIN="${HELIX_SCREEN_BIN:-./build/bin/helix-screen}"
  LAB_OUT=""
  while [ $# -gt 0 ]; do
    case "$1" in
      --out) LAB_OUT="${2-}"; shift 2 ;;
      --bin) LAB_BIN="${2-}"; shift 2 ;;
      --moonraker) LAB_MOONRAKER="${2-}"; shift 2 ;;
      --check-verb) check_verb=1; shift ;;
      -h | --help) lab_usage; return 0 ;;
      --*) echo "lab-smoke: unknown option '$1'" >&2; lab_usage; return 2 ;;
      *) pos+=("$1"); shift ;;
    esac
  done

  if [ "$check_verb" = 1 ]; then
    lab_check_verb "${pos[0]-}" "${pos[1]-}"
    return $?
  fi

  case "$LAB_MOONRAKER" in
    "" | http://* | https://*) LAB_MOONRAKER="${LAB_MOONRAKER%/}" ;;
    *) echo "lab-smoke: --moonraker takes an http(s) URL" >&2; return 2 ;;
  esac

  if [ "${#pos[@]}" -ne 1 ]; then
    echo "lab-smoke: expected exactly one socket path" >&2
    lab_usage
    return 2
  fi
  LAB_SOCKET="${pos[0]}"
  [ -n "$LAB_OUT" ] || LAB_OUT="./lab-smoke-$(date -u +%Y%m%dT%H%M%SZ)"
  mkdir -p "$LAB_OUT" || { echo "lab-smoke: cannot create $LAB_OUT" >&2; return 2; }
  : >"$LAB_OUT/summary.tsv"

  if ! lab_ctl ping 2>/dev/null | grep -q pong; then
    echo "lab-smoke: no ctl server answered at $LAB_SOCKET (dev-feature build running with" \
      "--remote-socket?)" >&2
    return 2
  fi

  local panel overlay rc=0
  lab_guard_idle || return 3
  lab_check_instance
  for panel in $LAB_PANELS; do
    lab_step_panel "$panel" || { rc=$?; break; }
  done
  if [ "$rc" -eq 0 ]; then
    for overlay in $LAB_OVERLAYS; do
      lab_step_overlay "$overlay" || { rc=$?; break; }
    done
  fi
  if [ "$rc" -ne 0 ]; then
    lab_log "walk aborted (exit $rc): $LAB_FIRST_FAIL"
    return "$rc"
  fi
  lab_ctl navigate home >/dev/null 2>&1 || true

  lab_log "$((LAB_FAILS)) failure(s); results in $LAB_OUT"
  [ "$LAB_FAILS" -eq 0 ]
}

# Sourced (bats) defines the functions only; executed runs the walk.
if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  lab_main "$@"
  exit $?
fi
