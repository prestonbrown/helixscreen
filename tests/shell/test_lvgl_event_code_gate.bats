#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/gen_lvgl_event_codes.py - the generator that mirrors
# LVGL's lv_event_code_t into the crash worker's code -> name table.

GEN="scripts/gen_lvgl_event_codes.py"
WORKER="server/crash-worker/src/index.ts"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1

    # A throwaway copy of just what the generator reads and writes. Its REPO is
    # derived from its own path, so this is enough of a tree - and it keeps
    # every mutation below out of the real working copy.
    TREE="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$TREE/scripts" "$TREE/lib/lvgl/include/lvgl/core" "$TREE/server/crash-worker/src"
    cp "$GEN" "$TREE/scripts/"
    cp lv_conf.h "$TREE/lv_conf.h"
    cp lib/lvgl/include/lvgl/core/lv_event.h "$TREE/lib/lvgl/include/lvgl/core/"
    cp "$WORKER" "$TREE/$WORKER"
    GEN_COPY="$TREE/scripts/gen_lvgl_event_codes.py"
    WORKER_COPY="$TREE/$WORKER"
}

@test "a code added to the enum fails --check" {
    require_gnu_sed
    # What LVGL 9.5 did: an enumerator inserted mid-list shifts everything after
    # it. This is the shape the old hand-maintained table slept through.
    sed -i 's/    LV_EVENT_DELETE,/    LV_EVENT_BRAND_NEW,\n    LV_EVENT_DELETE,/' \
        "$TREE/lib/lvgl/include/lvgl/core/lv_event.h"
    run python3 "$GEN_COPY" --check
    [ "$status" -eq 1 ]
    run python3 "$GEN_COPY"
    [ "$status" -eq 0 ]
    run grep -qE '^ *49: "DELETE",' "$WORKER_COPY"
    [ "$status" -eq 0 ]
}

@test "an unevaluable conditional aborts instead of renumbering silently" {
    require_gnu_sed
    sed -i 's/^#if LV_USE_TRANSLATION$/#if defined(SOMETHING) \&\& OTHER/' \
        "$TREE/lib/lvgl/include/lvgl/core/lv_event.h"
    run python3 "$GEN_COPY"
    [ "$status" -ne 0 ]
    [[ "$output" == *"cannot evaluate"* ]]
}

