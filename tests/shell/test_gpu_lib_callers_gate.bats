#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_gpu_lib_callers.py: only reviewed objects may
# call into the runtime-loaded GPU libraries, or into the LVGL drivers that
# call them ungated. Each test builds a scratch build directory with real
# objects compiled by the host compiler, a trampoline table in the shape
# Implib.so writes, and its own allowlist.

GATE="scripts/check_gpu_lib_callers.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    BUILD="$BATS_TEST_TMPDIR/build"
    mkdir -p "$BUILD/implib"
    printf 'static const char *const sym_names[] = {\n  "drmModeGetResources",\n  "gbm_create_device",\n  0\n};\n' \
        > "$BUILD/implib/libdrm.so.2.init.c"
    ALLOWED="$BATS_TEST_TMPDIR/allowed.json"
    cat > "$ALLOWED" << 'EOF'
{"allowed": {"obj/api/backend.o": "gated", "obj/drivers/drm_driver.o": "driver"},
 "drivers": ["obj/drivers/drm_driver.o"]}
EOF
    # The reviewed backend calls the library and the driver; the driver calls
    # the library and exports drm_driver_create.
    object_calling obj/api/backend.o drmModeGetResources drm_driver_create
    object_defining obj/drivers/drm_driver.o drm_driver_create gbm_create_device
}

# Compile $BUILD/$1, a function that calls each remaining argument.
object_calling() {
    local obj="$BUILD/$1"
    shift
    mkdir -p "$(dirname "$obj")"
    {
        local fn
        for fn in "$@"; do printf 'void %s(void);\n' "$fn"; done
        printf 'void call_them(void) {'
        for fn in "$@"; do printf ' %s();' "$fn"; done
        printf ' }\n'
    } > "$BATS_TEST_TMPDIR/src.c"
    cc -c "$BATS_TEST_TMPDIR/src.c" -o "$obj"
}

# Compile $BUILD/$1, which defines function $2 and calls $3.
object_defining() {
    local obj="$BUILD/$1"
    mkdir -p "$(dirname "$obj")"
    printf 'void %s(void);\nvoid %s(void) { %s(); }\n' "$3" "$2" "$3" > "$BATS_TEST_TMPDIR/src.c"
    cc -c "$BATS_TEST_TMPDIR/src.c" -o "$obj"
}

gate() {
    run python3 "$GATE" --build-dir "$BUILD" --allowed "$ALLOWED"
}

@test "passes when only reviewed objects call a stubbed function or a driver" {
    object_calling obj/system/other.o printf
    gate
    [ "$status" -eq 0 ] || fail "expected a pass: $output"
    contains "2 reviewed objects" "$output"
}

@test "fails, naming the object and function, when an unreviewed object calls the library" {
    object_calling obj/ui/new_panel.o drmModeGetResources
    gate
    [ "$status" -eq 1 ] || fail "expected a failure: $output"
    contains "obj/ui/new_panel.o: drmModeGetResources" "$output"
}

@test "fails on an object whose calls nm cannot list" {
    local row kind want obj="$BUILD/obj/ui/bad.o" src="$BATS_TEST_TMPDIR/bad.c"
    mkdir -p "$BUILD/obj/ui"
    printf 'void drmModeGetResources(void);\nvoid f(void) { drmModeGetResources(); }\n' > "$src"
    for row in 'stripped|obj/ui/bad.o: no symbol table' 'lto|obj/ui/bad.o: an LTO object' 'garbage|exited'; do
        IFS='|' read -r kind want <<<"$row"
        rm -f "$obj"
        case "$kind" in
            stripped) cc -c "$src" -o "$obj" && strip --strip-all "$obj" ;;
            lto) gcc -flto -c "$src" -o "$obj" ;;
            garbage) echo "not an object" > "$obj" ;;
        esac
        gate
        [ "$status" -eq 1 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

@test "fails when there is no trampoline table to read" {
    rm "$BUILD/implib/libdrm.so.2.init.c"
    gate
    [ "$status" -eq 1 ] || fail "a gate with nothing to compare must not pass: $output"
    contains "no trampoline tables" "$output"
}
