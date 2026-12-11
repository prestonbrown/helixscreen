#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The compact translation packs are build output (TRANS_HXTR in mk/translations.mk):
# make writes them from ui_xml/translations/*.xml, and writes them again when an
# XML or the writer changes, so editing a translation and running make is enough.

load helpers

setup() {
    REPO="$BATS_TEST_DIRNAME/../.."
    TREE="$BATS_TEST_TMPDIR/tree"
    mkdir -p "$TREE/ui_xml/translations" "$TREE/src/generated"
    ln -s "$(cd "$REPO" && pwd)/scripts" "$TREE/scripts"
    ln -s "$(cd "$REPO" && pwd)/include" "$TREE/include"
    cp "$REPO"/tests/fixtures/compact_translation/q[vxy].xml "$TREE/ui_xml/translations/"
    echo '<translations languages="en"><translation tag="Cancel" en="Cancel"/></translations>' \
        > "$TREE/ui_xml/translations/en.xml"
    # The merged catalogue and the HELIX_LANG stamp, up to date, so the YAML
    # generator (its own rule) has nothing to do.
    : > "$TREE/src/generated/.helix-lang-stamp"
    touch -d '2 seconds ago' "$TREE/src/generated/.helix-lang-stamp"
    echo '<translations languages="qx"/>' > "$TREE/ui_xml/translations/translations.xml"
}

run_make() {
    run make --no-print-directory -f "$REPO/mk/translations.mk" -C "$TREE" ECHO=@echo Q=@ \
        ui_xml/translations/_keys.hxtr
}

@test "make writes a pack for each loaded language and none for the rest" {
    run_make
    [ "$status" -eq 0 ] || fail "make failed: $output"
    (cd "$TREE/ui_xml/translations" && ls ./*.hxtr) > "$BATS_TEST_TMPDIR/packs"
    run cat "$BATS_TEST_TMPDIR/packs"
    [ "$output" = "$(printf '%s\n' ./_keys.hxtr ./_keys.qv.hxtr ./qv.hxtr ./qx.hxtr ./qy.hxtr)" ] \
        || fail "packs: $output"
}

@test "make leaves fresh packs alone and rewrites them after an XML edit" {
    run_make
    [ "$status" -eq 0 ] || fail "first make failed: $output"
    run_make
    [ "$status" -eq 0 ] || fail "second make failed: $output"
    [[ "$output" != *"Writing compact translation packs"* ]] || fail "rewrote fresh packs: $output"

    sed -i 's/Annuler/Abandonner/' "$TREE/ui_xml/translations/qx.xml"
    run_make
    [ "$status" -eq 0 ] || fail "third make failed: $output"
    mkdir -p "$BATS_TEST_TMPDIR/yaml"
    for lang in qv qx qy; do : > "$BATS_TEST_TMPDIR/yaml/$lang.yml"; done
    run python3 "$REPO/scripts/compact_translation_pack.py" check \
        "$TREE/ui_xml/translations" "$TREE/ui_xml/translations" --yaml-dir "$BATS_TEST_TMPDIR/yaml"
    [ "$status" -eq 0 ] || fail "packs stale after the edit: $output"
}

# The prerequisites of <target> in a make database, as one line of words.
prereqs_of() {
    grep -E "^$1:( |$)" "$2" | grep -v '+=' | sed "s|^$1:||" | tr '\n' ' '
}

@test "every goal that runs or ships the app writes the packs first" {
    db="$BATS_TEST_TMPDIR/make_db"
    # _PARALLEL_CHECKED selects the second phase of `all`, the one with prerequisites.
    make_db _PARALLEL_CHECKED=1 > "$db"
    for target in all build/bin/helix-tests install release-pi release-pi32 release-armv7 \
            release-mips release-k2 release-snapmaker-u1 release-x86 release-x86-desktop \
            deploy-pi deploy-ad5m deploy-k1 lab-payload; do
        words=" $(prereqs_of "$target" "$db") "
        [[ "$words" == *" translation-packs "* ]] \
            || fail "$target does not depend on translation-packs: $words"
    done
}
