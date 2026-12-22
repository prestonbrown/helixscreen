#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

setup() {
    load helpers
    CHECK="$BATS_TEST_DIRNAME/../../scripts/perf-farm-check.sh"
    export STOP_MARK="$BATS_TEST_TMPDIR/stopped"
    export SSH_CALLS="$BATS_TEST_TMPDIR/ssh-calls"
    export BUDGETS="$BATS_TEST_TMPDIR/budgets.json"
    cat >"$BUDGETS" <<EOF
{"devices":[{"name":"rig","ssh":"root@rig.invalid","binary":"/nonexistent/bin/helix-screen",
  "service_stop":"touch $STOP_MARK","service_start":"true","idle_budget_pct":10}]}
EOF
    # The device is this machine: ssh runs its last argument here, reading the script from stdin.
    mock_command_script ssh '
printf "ssh %s\n" "$*" >> "$SSH_CALLS"
for last; do :; done
exec sh -c "$last"'
    mock_command_script sshpass 'printf "sshpass SSHPASS=%s\n" "$SSHPASS" >> "$SSH_CALLS"; shift; exec "$@"'
    mock_command_script wget 'exit 1'
}

moonraker_says() {
    mock_command_script curl "printf '%s' '{\"result\": {\"status\": {\"print_stats\": {\"state\": \"$1\"}}}}'"
}

@test "a printer it cannot ask about is left alone, never stopped" {
    mock_command_script curl 'exit 7'
    run "$CHECK"
    [ "$status" -eq 2 ]
    contains "could not read print_stats.state" "$output"
    [ ! -e "$STOP_MARK" ]
}

@test "a printing or paused printer is left alone" {
    for state in printing paused; do
        moonraker_says "$state"
        run "$CHECK"
        [ "$status" -eq 2 ]
        contains "the printer is busy (print_stats.state=$state)" "$output"
        [ ! -e "$STOP_MARK" ]
    done
}

# Moonraker answers each query with the next word of $STATES, then repeats the last.
moonraker_says_in_turn() {
    export STATES="$1" TURN="$BATS_TEST_TMPDIR/turn"
    : >"$TURN"
    mock_command_script curl '
echo x >> "$TURN"
n=$(wc -l < "$TURN")
set -- $STATES
while [ "$n" -gt 1 ] && [ "$#" -gt 1 ]; do shift; n=$((n - 1)); done
printf "{\"status\": {\"print_stats\": {\"state\": \"%s\"}}}" "$1"'
}

@test "a print started just before the stop keeps its UI" {
    moonraker_says_in_turn "standby printing"
    run "$CHECK"
    contains "the printer is busy (print_stats.state=printing)" "$output"
    [ ! -e "$STOP_MARK" ]
}

@test "a state it does not know is refused" {
    moonraker_says_in_turn "startup"
    run "$CHECK"
    contains "unknown print_stats.state=startup" "$output"
    [ ! -e "$STOP_MARK" ]
}

@test "a print started during the run ends it and brings the UI back" {
    export START_MARK="$BATS_TEST_TMPDIR/started"
    sed -i.bak "s|\"service_start\":\"true\"|\"service_start\":\"touch $START_MARK\"|" "$BUDGETS"
    mock_command_script ps 'echo "123 root 0:00 /nonexistent/bin/helix-screen"'
    moonraker_says_in_turn "standby standby printing"
    run "$CHECK"
    [ -e "$STOP_MARK" ]
    [ -e "$START_MARK" ]
    contains "the printer is busy (print_stats.state=printing)" "$output"
    lacks "SERVICE DID NOT RESTART" "$output"
}

# The device answers the measuring call with these lines; the reachability probe succeeds.
device_answers() {
    export ANSWER="$1"
    mock_command_script ssh '
for last; do :; done
case "$last" in true) exit 0 ;; esac
cat >/dev/null
printf "%b\n" "$ANSWER"'
}

