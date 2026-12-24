#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Three scripts split a release archive name by hand. scripts/generate-manifest.sh

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

PLATFORMS=(pi pi32 ad5m ad5x cc1 k1 k2 x86 x86-desktop snapmaker-u1 android-arm64)
VERSIONS=(0.99.118 1.1.0 1.1.0-beta.1 1.1.0-rc.2 1.1.0-2 1.1.0-11)

# Each helper reads the expression out of the file that owns it. Copying the
# expression into this file instead would assert that a copy matches itself.
manifest_regex() {
    sed -n 's/.*=~ \(\^helixscreen-(\.+)\\\.zip\$\) \]\].*/\1/p' scripts/generate-manifest.sh | head -1
}

dev_release_expr() {
    grep -o "s/\^helixscreen-.*\.zip\$/\\\\1/p" scripts/dev-release.sh | head -1
}

installer_expr() {
    grep -o "s/\.\*helixscreen-.*/p" scripts/lib/installer/release.sh | head -1
}

@test "both zip parsers recover the same platform across the matrix" {
    local mre dev plat name got_plat got_dev
    mre="$(manifest_regex)"
    dev="$(dev_release_expr)"

    for plat in "${PLATFORMS[@]}"; do
        name="helixscreen-${plat}.zip"

        [[ "$name" =~ $mre ]] || fail "generate-manifest.sh does not match $name"
        got_plat="${BASH_REMATCH[1]}"
        [ "$got_plat" = "$plat" ] \
            || fail "generate-manifest.sh read platform [$got_plat] from $name, want [$plat]"

        got_dev="$(echo "$name" | sed -n -E "$dev")"
        [ "$got_dev" = "$plat" ] \
            || fail "dev-release.sh read platform [$got_dev] from $name, want [$plat]"
    done
}

@test "the installer recovers the version of a versioned tarball across the matrix" {
    local ins plat ver name got_ver
    ins="$(installer_expr)"
    for plat in "${PLATFORMS[@]}"; do
        for ver in "${VERSIONS[@]}"; do
            name="helixscreen-${plat}-v${ver}.tar.gz"
            got_ver="$(echo "$name" | sed -n "$ins")"
            [ "$got_ver" = "v${ver}" ] \
                || fail "installer read version [$got_ver] from $name, want [v${ver}]"
        done
    done
}
