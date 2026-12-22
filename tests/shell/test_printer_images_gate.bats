#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_printer_images.py: every image
# printer_database.json names (an entry's own and each image_variants one) is
# on disk, since a missing one silently renders generic-corexy. KNOWN_MISSING
# is a ratchet: a listed image stays quiet until its art lands, and then the
# gate fails until the entry leaves the list.
#
# The gate reads the database and images relative to its own location, so each
# test runs a copy inside a scratch tree.

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"
    mkdir -p "$WORK/scripts" "$WORK/assets/config" "$WORK/assets/images/printers"
    cp scripts/check_printer_images.py "$WORK/scripts/"
    touch "$WORK/assets/images/printers/voron-2.png" "$WORK/assets/images/printers/ender-3.png"
    # The copy under test carries its own KNOWN_MISSING entry, so the fixture
    # does not depend on whether the real list is empty.
    KNOWN="known-missing-fixture.png"
    sed -i -E "s/^KNOWN_MISSING: set\[str\] = .*/KNOWN_MISSING: set[str] = {\"$KNOWN\"}/" "$WORK/scripts/check_printer_images.py"
    grep -q "$KNOWN" "$WORK/scripts/check_printer_images.py" || fail "could not seed KNOWN_MISSING in the gate copy"
}

# row STATUS PRINTERS EXPECTED [ABSENT]: run the gate over a database of those entries.
row() {
    printf '{"printers": [%s]}\n' "$2" > "$WORK/assets/config/printer_database.json"
    run python3 "$WORK/scripts/check_printer_images.py"
    [ "$status" -eq "$1" ] && [[ "$output" == *"$3"* ]] && { [ -z "${4-}" ] || [[ "$output" != *"$4"* ]]; } \
        || { echo "row '$2': status $status, want $1 '$3': $output"; return 1; }
}

@test "flags a referenced image that is not on disk" {
    row 1 '{"id": "voron_2", "image": "voron-2.png"}, {"id": "bambu_x1", "image": "bambu-x1.png"}' \
        "bambu-x1.png  <- bambu_x1" "voron-2.png"
    row 1 '{"id": "ender", "image": "ender-3.png", "image_variants": [{"image": "ender-3-s1.png"}]}' \
        "ender-3-s1.png"
}

@test "quiet on resolving, empty and known-missing references until the art lands" {
    row 0 '{"id": "v", "image": "voron-2.png", "image_variants": [{"image": "ender-3.png"}, "not-a-dict"]}' \
        "every database reference resolves"
    row 0 '{"id": "a"}, {"id": "b", "image": ""}' ""
    row 0 "{\"id\": \"k\", \"image\": \"$KNOWN\"}" "1 known-missing"
    touch "$WORK/assets/images/printers/$KNOWN"
    row 1 "{\"id\": \"k\", \"image\": \"$KNOWN\"}" "now have artwork"
    contains "$KNOWN" "$output"
}
