#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for release packaging — gitignore, install.sh, LZ4 compression
# Split from test_release_packaging.bats for parallel execution.

load helpers

# Overridable so these gates can be proven to FIRE against a hand-broken copy:
#   sed '/^release-x86:/,/^$/{/release-clean-assets/d}' mk/cross.mk > /tmp/c.mk
#   HELIX_TEST_CROSS_MK=/tmp/c.mk bats tests/shell/test_release_packaging_artifacts.bats
CROSS_MK="${HELIX_TEST_CROSS_MK:-mk/cross.mk}"

# ============================================================================
# Release targets call release-clean-assets
# ============================================================================

# The release targets, enumerated from mk/cross.mk itself. Aggregates and
# housekeeping targets are excluded: release-all only depends on the others and
# release-clean/-clean-assets ship nothing.
#
# Deriving the list is the whole point. Both tests below used to compare an
# occurrence count against a hand-written floor (>= 7 against real counts of 12
# and 10), so a target could drop its cleanup call — or a whole new platform
# could arrive without one — and the numbers still cleared the bar. The stale
# 7-element array in the second test had already missed release-ad5x,
# release-cc1 and release-x86.
# Recipe body of target $1: the lines after it, up to the first line that is
# neither indented nor blank. A recipe that delegates to the shared
# release-package macro is followed by that macro's body, so the checks below
# see what the target actually runs, and fail for a target that stops calling it.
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

@test "every release target calls release-clean-assets" {
    local targets
    targets=$(release_targets "$CROSS_MK")
    # A regex that stops matching would empty the list and pass vacuously.
    [ "$(printf '%s\n' "$targets" | wc -l)" -ge 8 ] || fail "release_targets() found only: $targets"

    local t missing=""
    for t in $targets; do
        release_recipe "$t" | grep -q 'release-clean-assets' || missing="$missing $t"
    done
    [ -z "$missing" ] || fail "release targets missing the release-clean-assets call:$missing"
}

# ============================================================================
# Source tree doesn't contain files that shouldn't be deployed
# ============================================================================

@test "CJK fonts are gitignored" {
    grep -q 'NotoSansCJK' .gitignore
}

# ============================================================================
# install.sh included in release packages
# ============================================================================

@test "every release target copies install.sh into the package root" {
    # update_checker.cpp extracts helixscreen/INSTALLER_FILENAME from the tarball
    # to run the version-matched installer. A target that skips the cp ships a
    # package whose self-update fails with "Installer not found".
    local targets
    targets=$(release_targets "$CROSS_MK")
    [ "$(printf '%s\n' "$targets" | wc -l)" -ge 8 ] || fail "release_targets() found only: $targets"

    local t missing=""
    for t in $targets; do
        release_recipe "$t" \
            | grep -qE 'cp \$\(INSTALLER_BUNDLE\).*\$\(RELEASE_DIR\)' \
            || missing="$missing $t"
    done
    [ -z "$missing" ] || fail "release targets not packaging the installer:$missing"
}

# ============================================================================
# moonraker-plugin included in release packages
# ============================================================================

@test "a staged release tree carries the licenses and the plugin without tests or pyc" {
    # HelixPluginInstaller resolves <install>/moonraker-plugin/install.sh next
    # to bin/helix-screen, so a release tree without the plugin dir breaks the
    # in-UI install/uninstall on every device. Run the real macro against a
    # temp stage dir rather than grepping its text: this proves the copy lands
    # AND that nothing later in the macro (dev-panel rm, minify) eats it.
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

    # The macro copies with `cp -r` and then deletes inside the copy, so the
    # tree it copies from is a real copy too: a symlinked source dir would land
    # in the stage as a link, and the deletes would reach through it.
    local src="$BATS_TEST_TMPDIR/src"
    mkdir -p "$src"
    cp -a ui_xml config moonraker-plugin LICENSE LICENSE-EXCEPTIONS.md COPYRIGHT "$src/"
    ln -s "$PWD/scripts" "$src/scripts"
    run make -C "$src" --no-print-directory -f "$mkfile" stage
    [ "$status" -eq 0 ] || fail "release-copy-xml-config failed: $output"

    [ -f "$stage/moonraker-plugin/install.sh" ] \
        || fail "release tree ships no moonraker-plugin/install.sh"
    [ -f "$stage/moonraker-plugin/helix_print.py" ] \
        || fail "release tree ships no moonraker-plugin/helix_print.py"
    [ ! -e "$stage/moonraker-plugin/tests" ] || fail "plugin tests shipped in release tree"
    [ -z "$(find "$stage/moonraker-plugin" -name __pycache__ -print -quit)" ] \
        || fail "bytecode cache shipped in release tree"

    # The check every package goes through passes this tree and refuses one without notices.
    (cd "$stage" && zip -qr ../full.zip .) || fail "cannot zip the stage"
    python3 scripts/third_party_notices.py check "$BATS_TEST_TMPDIR/full.zip" \
        || fail "staged tree lacks its license files"
    rm "$stage/licenses/THIRD-PARTY-NOTICES.txt"
    (cd "$stage" && zip -qr ../bare.zip .) || fail "cannot zip the stage"
    run python3 scripts/third_party_notices.py check "$BATS_TEST_TMPDIR/bare.zip"
    [ "$status" -ne 0 ] || fail "a package without notices passed"
}

# ============================================================================
# LZ4 compression enabled
# ============================================================================

@test "LV_USE_LZ4_INTERNAL is enabled in lv_conf.h" {
    grep -q '#define LV_USE_LZ4_INTERNAL.*1' lv_conf.h
}

@test "image generation scripts use LZ4 compression" {
    grep -q '\-\-compress.*LZ4' scripts/lib/lvgl_image_lib.sh
}

@test "3D splash generation uses LZ4 compression" {
    grep -q '"--compress".*"LZ4"' scripts/gen_splash_3d.py
}

# ============================================================================
# CA bundle ships in every release package
# ============================================================================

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
