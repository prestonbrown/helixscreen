#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# stop_cc1_competing_uis(): all three COSMOS sibling UIs are wrapped, so
# whichever one is screen_ui after an upgrade delegates to HelixScreen
# (OpenCentauri/cosmos#145).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

# Write a stock (non-wrapper) sibling init script that echoes its name + arg,
# so we can detect (a) whether it was replaced by a wrapper and (b) whether the
# .helix-bak backup still holds the stock original.
_make_stock_sibling() {
    local name="$1"
    cat > "$MOCK_ROOT/etc/init.d/$name" <<EOF
#!/bin/sh
# Stock COSMOS $name init (mocked)
echo "stock $name \$1"
EOF
    chmod +x "$MOCK_ROOT/etc/init.d/$name"
}

# (Re)write the config-manager mock. $1 = value returned by the 2-arg "get"
# form. The 3-arg "set" form always exits 1, modeling upstream rejecting any
# attempt to persist a value (and in particular 'helixscreen').
_make_config_manager() {
    local current="$1"
    cat > "$MOCK_ROOT/usr/bin/config-manager" <<EOF
#!/bin/sh
# Fake matching upstream behavior: exits 1 on the 3-arg "set" form
# (upstream only supports 2-arg get) and reports a fixed value on get,
# modeling the validator silently rejecting any set.
[ \$# -ne 2 ] && exit 1
echo $current
EOF
    chmod +x "$MOCK_ROOT/usr/bin/config-manager"
}

setup() {
    load helpers
    # competing_uis.sh falls back to `sed -i` on cosmos.conf when config-manager
    # refuses the value; that GNU form needs translating on a BSD host.
    install_gnu_sed_shim

    log_info() { echo "INFO: $*"; }
    log_warn() { echo "WARN: $*"; }
    export -f log_info log_warn

    # Mock root mirroring CC1 layout. SUDO stays empty so file ops happen
    # directly under MOCK_ROOT instead of the real /etc.
    export MOCK_ROOT="$BATS_TEST_TMPDIR/cc1"
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/etc/klipper/config" "$MOCK_ROOT/usr/bin"

    # All three stock COSMOS sibling init scripts present.
    _make_stock_sibling grumpyscreen
    _make_stock_sibling guppyscreen
    _make_stock_sibling atomscreen

    # HelixScreen init script (placeholder — installer normally drops this)
    cat > "$MOCK_ROOT/etc/init.d/helixscreen" <<'EOF'
#!/bin/sh
echo "helixscreen $1"
EOF
    chmod +x "$MOCK_ROOT/etc/init.d/helixscreen"

    # Minimal cosmos.conf
    cat > "$MOCK_ROOT/etc/klipper/config/cosmos.conf" <<'EOF'
[ui]
screen_ui = grumpyscreen
web_ui = mainsail
EOF

    # config-manager mimicking the upstream allowlist behavior. Default get
    # returns "grumpyscreen" (already a wrapped sibling).
    _make_config_manager grumpyscreen
    export PATH="$MOCK_ROOT/usr/bin:$PATH"

    # Read the production module body, substitute the absolute COSMOS path
    # PREFIXES to MOCK_ROOT, then source the patched copy. A directory-prefix
    # rewrite (not per-name) is required because the new code builds sibling
    # paths dynamically as /etc/init.d/${s}. The wrapper heredoc body's
    # `exec /etc/init.d/helixscreen "$@"` is also redirected by this rewrite.
    local patched="$BATS_TEST_TMPDIR/competing_uis.sh"
    sed -e "s|/etc/init.d|$MOCK_ROOT/etc/init.d|g" \
        -e "s|/etc/klipper|$MOCK_ROOT/etc/klipper|g" \
        -e "s|/usr/bin/update-cosmos|$MOCK_ROOT/usr/bin/update-cosmos|g" \
        "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh" > "$patched"

    # Safety net: the rewritten copy must NOT reference the real /etc tree.
    # (config-manager itself is found via PATH, so it is allowed to be bare.)
    ! grep -qE '(^|[^A-Za-z0-9_.-])/etc/init\.d' "$patched"
    ! grep -qE '(^|[^A-Za-z0-9_.-])/etc/klipper' "$patched"

    unset _HELIX_COMPETING_UIS_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$patched"
}

@test "cc1: all three siblings are wrapped, the backups stay stock over a re-run, and gui-switcher reaches helixscreen" {
    local run s
    for run in first second; do
        found_any=false
        run stop_cc1_competing_uis
        [ "$status" -eq 0 ]
        for s in grumpyscreen guppyscreen atomscreen; do
            grep -q "HELIXSCREEN_WRAPPER" "$MOCK_ROOT/etc/init.d/$s" && [ -x "$MOCK_ROOT/etc/init.d/$s" ] ||
                fail "$run run: $s is not wrapped"
            grep -q "Stock COSMOS $s" "$MOCK_ROOT/etc/init.d/$s.helix-bak" &&
                ! grep -q "HELIXSCREEN_WRAPPER" "$MOCK_ROOT/etc/init.d/$s.helix-bak" ||
                fail "$run run: $s backup is not the stock script"
        done
    done
    run "$MOCK_ROOT/etc/init.d/grumpyscreen" start
    [ "$status" -eq 0 ]
    [[ "$output" == *"helixscreen start"* ]]
}

# config-manager's set form always fails, so an unknown screen_ui is edited in
# cosmos.conf.
@test "cc1: screen_ui stays a wrapped sibling, an unknown one becomes grumpyscreen, never helixscreen" {
    local had
    for had in grumpyscreen none; do
        _make_config_manager "$had"
        printf '[ui]\nscreen_ui = %s\n' "$had" > "$MOCK_ROOT/etc/klipper/config/cosmos.conf"
        found_any=false
        run stop_cc1_competing_uis
        [ "$status" -eq 0 ] || fail "$had: $output"
        grep -qx "screen_ui = grumpyscreen" "$MOCK_ROOT/etc/klipper/config/cosmos.conf" ||
            fail "$had: $(cat "$MOCK_ROOT/etc/klipper/config/cosmos.conf")"
    done
}

@test "cc1: a sibling with no stock init script is skipped (no wrapper, no backup)" {
    # atomscreen is absent on this device — must not be created or backed up.
    rm -f "$MOCK_ROOT/etc/init.d/atomscreen"
    found_any=false
    run stop_cc1_competing_uis
    [ "$status" -eq 0 ]
    [ ! -e "$MOCK_ROOT/etc/init.d/atomscreen" ]
    [ ! -e "$MOCK_ROOT/etc/init.d/atomscreen.helix-bak" ]
    # The present siblings are still wrapped.
    grep -q "HELIXSCREEN_WRAPPER" "$MOCK_ROOT/etc/init.d/grumpyscreen"
    grep -q "HELIXSCREEN_WRAPPER" "$MOCK_ROOT/etc/init.d/guppyscreen"
}
