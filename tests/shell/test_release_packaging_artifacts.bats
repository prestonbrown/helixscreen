#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for release packaging — gitignore, install.sh, LZ4 compression
# Split from test_release_packaging.bats for parallel execution.

load helpers

CROSS_MK="${HELIX_TEST_CROSS_MK:-mk/cross.mk}"

release_recipe() {
    local body
    body=$(awk -v t="$1" '
        index($0, t ":") == 1 { inside = 1; next }
        inside && /^[^\t ]/ && NF { inside = 0 }
        inside { print }
    ' "$CROSS_MK")
    printf '%s\n' "$body"
    if printf '%s\n' "$body" | grep -q 'call release-package'; then release_package_body; fi
}

release_package_body() {
    awk '
        /^define release-package$/ { inside = 1; next }
        inside && /^endef/ { inside = 0 }
        inside { print }
    ' "$CROSS_MK"
}

@test "every release target cleans assets and copies install.sh into the package root" {
    local targets t missing=""
    targets=$(release_targets "$CROSS_MK")
    # A regex that stops matching would empty the list and pass vacuously.
    [ "$(printf '%s\n' "$targets" | wc -l)" -ge 8 ] || fail "release_targets() found only: $targets"
    for t in $targets; do
        release_recipe "$t" | grep -q 'release-clean-assets' || missing="$missing $t:clean-assets"
        release_recipe "$t" | grep -qE 'cp \$\(INSTALLER_BUNDLE\).*\$\(RELEASE_DIR\)' || missing="$missing $t:installer"
    done
    [ -z "$missing" ] || fail "release targets missing:$missing"
}

@test "a staged release tree carries the licenses and the plugin without tests or pyc" {
    cd "$BATS_TEST_DIRNAME/../.." || fail "cannot reach repo root"

    local stage="$BATS_TEST_TMPDIR/helixscreen" mkfile="$BATS_TEST_TMPDIR/stage.mk"
    mkdir -p "$stage"
    # DEV_PANEL_XML must come along: undefined, the macro's rm -f would target
    # $(1)/ui_xml/ itself (a directory rm -f cannot delete, so make fails).
    {
        grep -E '^DEV_PANEL_XML :=' "$CROSS_MK" || fail "DEV_PANEL_XML missing from $CROSS_MK"
        sed -n '/^define release-copy-xml-config/,/^endef/p' "$CROSS_MK"
        sed -n '/^define release-add-licenses/,/^endef/p' "$CROSS_MK"
        printf '\n.PHONY: stage\nstage:\n\t$(call release-copy-xml-config,%s)\n' "$stage"
        printf '\t$(call release-add-licenses,%s)\n' "$stage"
    } > "$mkfile"

    local src="$BATS_TEST_TMPDIR/src"
    mkdir -p "$src"
    cp -a ui_xml config moonraker-plugin LICENSE LICENSE-EXCEPTIONS.md COPYRIGHT "$src/"
    ln -s "$PWD/scripts" "$src/scripts"
    # The packs every release-* target writes first (translation-packs).
    python3 scripts/compact_translation_pack.py write "$src/ui_xml/translations" \
        || fail "cannot write the translation packs"
    run make -C "$src" --no-print-directory -f "$mkfile" stage
    [ "$status" -eq 0 ] || fail "release-copy-xml-config failed: $output"

    [ -f "$stage/moonraker-plugin/install.sh" ] \
        || fail "release tree ships no moonraker-plugin/install.sh"
    [ -f "$stage/moonraker-plugin/helix_print.py" ] \
        || fail "release tree ships no moonraker-plugin/helix_print.py"
    [ ! -e "$stage/moonraker-plugin/tests" ] || fail "plugin tests shipped in release tree"
    [ -z "$(find "$stage/moonraker-plugin" -name __pycache__ -print -quit)" ] \
        || fail "bytecode cache shipped in release tree"
    [ -f "$stage/ui_xml/translations/de.hxtr" ] || fail "release tree ships no German pack"
    [ -z "$(find "$stage/ui_xml/translations" -name '*.xml' -print -quit)" ] \
        || fail "translation XML shipped in release tree"

    # The check every package goes through passes this tree and refuses one without notices.
    (cd "$stage" && zip -qr ../full.zip .) || fail "cannot zip the stage"
    python3 scripts/third_party_notices.py check "$BATS_TEST_TMPDIR/full.zip" \
        || fail "staged tree lacks its license files"
    rm "$stage/licenses/THIRD-PARTY-NOTICES.txt"
    (cd "$stage" && zip -qr ../bare.zip .) || fail "cannot zip the stage"
    run python3 scripts/third_party_notices.py check "$BATS_TEST_TMPDIR/bare.zip"
    [ "$status" -ne 0 ] || fail "a package without notices passed"
}

@test "release-package installs certs/ca-certificates.crt and fails without a bundle" {
    release_package_body | grep -q 'certs/ca-certificates.crt' || fail "release-package no longer installs the CA bundle"
    release_package_body | grep -q 'CA_BUNDLE' || fail "release-package has no host-bundle fallback"
    release_package_body | grep -qE 'exit 1' || fail "release-package does not fail on a missing bundle"
    local t missing=""
    for t in $(release_targets "$CROSS_MK"); do
        release_recipe "$t" | grep -q 'call release-package' || missing="$missing $t"
    done
    [ -z "$missing" ] || fail "release targets bypassing release-package:$missing"
}
