#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_layering.py (prestonbrown/helixscreen#1946): from its
# fork point a branch may not add an include that points up the layer stack. The
# ratchet is proven to fail on the shape it guards (a new upward include, in a .cpp
# or in a header a lower layer owns, with no grant) and to stay quiet on the idioms
# beside it (a grandfathered edge, a rename, a grant, a header-only header, an
# unlayered directory).

load helpers

SCRIPTS="$BATS_TEST_DIRNAME/../../scripts"
GATE="$SCRIPTS/check_layering.py"

setup() {
    REPO="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    mkdir -p "$REPO/src/printer" "$REPO/src/ui" "$REPO/src/ui/notify" "$REPO/src/application" "$REPO/include"
    git -C "$REPO" init -q -b main
    git -C "$REPO" config user.email t@example.com
    git -C "$REPO" config user.name t
    echo '#pragma once' > "$REPO/include/ui_status_banner.h"
    echo '#include "ui_status_banner.h"' > "$REPO/src/ui/notify/ui_status_banner.cpp"
    echo '#pragma once' > "$REPO/include/printer_state.h"
    printf '#include "printer_state.h"\n#include "ui_status_banner.h"\n' > "$REPO/src/printer/printer_state.cpp"
    echo '#include "printer_state.h"' > "$REPO/src/printer/clean.cpp"
    echo '#pragma once' > "$REPO/include/header_only.h"
    echo '#pragma once' > "$REPO/include/app_wiring.h"
    echo '#include "app_wiring.h"' > "$REPO/src/application/app_wiring.cpp"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm base
    BASE=$(git -C "$REPO" rev-parse HEAD)
    git -C "$REPO" checkout -qb feature
}

commit_all() {
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm "$1" ${2:+-m "$2"}
}

layering() {
    run python3 "$GATE" --root "$REPO" --base "$BASE"
}

@test "a new upward include fails and names the file, the header and both layers" {
    echo '#include "ui_status_banner.h"' >> "$REPO/src/printer/clean.cpp"
    commit_all "toast from the printer"
    layering
    [ "$status" -eq 1 ]
    contains "src/printer/clean.cpp: upward includes grew 0 -> 1" "$output"
    contains "include/ui_status_banner.h (src/ui, ui) from state" "$output"
    contains "Layering: src/printer/clean.cpp <reason>" "$output"
}

@test "an upward include spelled with a parent directory is counted" {
    echo '#include "../ui/ui_panel_thing.h"' >> "$REPO/src/printer/clean.cpp"
    echo '#pragma once' > "$REPO/src/ui/ui_panel_thing.h"
    echo '#include "ui_panel_thing.h"' > "$REPO/src/ui/ui_panel_thing.cpp"
    commit_all "a relative include"
    layering
    [ "$status" -eq 1 ]
    contains "src/printer/clean.cpp: upward includes grew 0 -> 1" "$output"
}

@test "an upward include the fork point already has is grandfathered, and may be removed" {
    echo '// touched' >> "$REPO/src/printer/printer_state.cpp"
    commit_all "touch"
    layering
    [ "$status" -eq 0 ]
    contains "upward includes 1 -> 1" "$output"
    echo '#include "printer_state.h"' > "$REPO/src/printer/printer_state.cpp"
    commit_all "drop the toast"
    layering
    [ "$status" -eq 0 ]
    contains "upward includes 1 -> 0" "$output"
}

@test "a header a lower layer owns may not start including an upper layer's header" {
    echo '#include "ui_status_banner.h"' >> "$REPO/include/printer_state.h"
    commit_all "toast from the state header"
    layering
    [ "$status" -eq 1 ]
    contains "include/printer_state.h: upward includes grew 0 -> 1" "$output"
}

@test "a header under include/core/ belongs to core, so a state file including it is not upward" {
    mkdir -p "$REPO/include/core"
    echo '#pragma once' > "$REPO/include/core/queue_bridge.h"
    echo '#include "core/queue_bridge.h"' >> "$REPO/src/printer/clean.cpp"
    echo '#include "ui_status_banner.h"' >> "$REPO/include/core/queue_bridge.h"
    commit_all "core header"
    layering
    [ "$status" -eq 1 ]
    contains "include/core/queue_bridge.h: upward includes grew 0 -> 1" "$output"
    lacks "clean.cpp" "$output"
}

@test "a header with no .cpp but a ui_ name or an include/ui/ path belongs to ui" {
    echo '#pragma once' > "$REPO/include/ui_nav.h"
    mkdir -p "$REPO/include/ui"
    echo '#pragma once' > "$REPO/include/ui/widget_helpers.h"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm "two header-only ui headers"
    BASE=$(git -C "$REPO" rev-parse HEAD)
    echo '#include "ui_nav.h"' >> "$REPO/src/printer/clean.cpp"
    echo '#include "ui/widget_helpers.h"' >> "$REPO/src/printer/printer_state.cpp"
    commit_all "nav and helpers from the printer"
    layering
    [ "$status" -eq 1 ]
    contains "src/printer/clean.cpp: upward includes grew 0 -> 1" "$output"
    contains "include/ui_nav.h (src/ui, ui) from state" "$output"
    contains "src/printer/printer_state.cpp: upward includes grew 1 -> 2" "$output"
    contains "include/ui/widget_helpers.h (src/ui, ui) from state" "$output"
}

@test "src/printer may not include the toast manager, by the shipped ban list" {
    echo '#pragma once' > "$REPO/include/ui_toast_manager.h"
    echo '#include "ui_toast_manager.h"' > "$REPO/src/ui/notify/ui_toast_manager.cpp"
    echo '#include "ui_toast_manager.h"' >> "$REPO/src/printer/clean.cpp"
    commit_all "toast from the printer" "Layering: src/printer/clean.cpp the grant does not lift a ban"
    layering
    [ "$status" -eq 1 ]
    contains "src/printer/clean.cpp includes include/ui_toast_manager.h: src/printer no longer includes it anywhere" "$output"
}

# --- wiring ---------------------------------------------------------------------
#
# A commit and a landing meet the layer map through scripts/design_ratchets.py, which
# names each new upward include and warns (tests/shell/test_design_ratchets_gate.bats).

