#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Keeps the timezone picker and the bundled TZif database in sync.

SRC="src/settings/display_settings_manager.cpp"
REGEN="scripts/regen_zoneinfo.sh"
BUNDLE="assets/zoneinfo"

# Extract the IANA ids from kTimezoneEntries — the second string of each
# {"Display (+0:00)", "Area/Location"} pair, between the array's braces.
extract_ids() {
    sed -n '/^static const TimezoneEntry kTimezoneEntries\[\] = {/,/^};/p' "$SRC" |
        sed -n 's/.*{[[:space:]]*"[^"]*"[[:space:]]*,[[:space:]]*"\([^"]*\)"[[:space:]]*[,}].*/\1/p'
}

@test "every offered timezone is bundled in assets/zoneinfo/" {
    local missing=""
    [ "$(extract_ids | wc -l)" -gt 20 ]
    while read -r zone; do
        [ -n "$zone" ] || continue
        if [ ! -f "$BUNDLE/$zone" ]; then
            missing="$missing $zone"
        fi
    done < <(extract_ids)

    if [ -n "$missing" ]; then
        echo "Offered in kTimezoneEntries but NOT in $BUNDLE/:$missing"
        echo "Re-run: $REGEN"
        false
    fi
}

@test "regen script lists exactly the offered zones when asked" {
    run bash "$REGEN" --list
    [ "$status" -eq 0 ]

    local expected actual
    expected=$(extract_ids | LC_ALL=C sort)
    actual=$(printf '%s\n' "$output" | LC_ALL=C sort)
    [ "$expected" = "$actual" ]
}

@test "each POSIX rule matches its bundled zone's TZif footer" {
    # The ESP32 firmware applies the POSIX column (newlib reads no zoneinfo), so
    # a rule that drifts from the bundle shows the wrong time there and nowhere else.
    local bad="" rows=0
    while IFS='|' read -r zone posix; do
        [ -n "$zone" ] || continue
        rows=$((rows + 1))
        local footer
        footer=$(tail -n 1 "$BUNDLE/$zone")
        [ "$posix" = "$footer" ] || bad="$bad $zone($posix != $footer)"
    done < <(sed -n '/^static const TimezoneEntry kTimezoneEntries\[\] = {/,/^};/p' "$SRC" |
        sed -n 's/.*{[[:space:]]*"[^"]*"[[:space:]]*,[[:space:]]*"\([^"]*\)"[[:space:]]*,[[:space:]]*"\([^"]*\)"[[:space:]]*}.*/\1|\2/p')

    # A row without a POSIX column parses as an id but not as a triple.
    [ "$rows" -eq "$(extract_ids | wc -l)" ]
    if [ -n "$bad" ]; then
        echo "POSIX rule differs from the bundle:$bad"
        false
    fi
}
