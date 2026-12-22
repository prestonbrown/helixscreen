#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_lfs_sites.py: every site that needs a 64-bit off_t
# on a 32-bit target still gets one. Each site's cases run it alone with --only;
# the last cases prove a default run checks every site.
#
# gcode: the compiler cannot cover this at PR time. The static_assert in
# gcode_data_source.cpp only fails on a 32-bit target, and pi32/ad5m/cc1/k1 are in
# release.yml's matrix, not build.yml's - on x86_64 PR CI off_t is already 8 bytes
# and the assertion passes trivially. Drop the mk/rules.mk override and everything
# stays green until release. The source-define case is the one worth having: a
# `#define _FILE_OFFSET_BITS` in the .cpp looks like the obvious simplification of
# the build rule and is a complete no-op, because $(FORCED_INCLUDE) force-includes
# lvgl_pch.h ahead of the source and glibc latches the value first.
#
# drm: the failure is invisible. LVGL's drm_allocate_dumb() mmaps at an offset DRM
# allocates from 4 GiB upward; on a 32-bit target off_t is 32 bits without
# large-file support, the offset is truncated, the mmap fails, and HelixScreen
# quietly falls back to fbdev. What is enforceable is the shape of the fix: the
# patch exists, the build applies it, and the define still sits above the first
# #include.

GATE="scripts/check_lfs_sites.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    GFIX="${BATS_TEST_TMPDIR:-$(mktemp -d)}/gcode_lfs"
    DFIX="${BATS_TEST_TMPDIR:-$(mktemp -d)}/drm_gate"
    mkdir -p "$GFIX" "$DFIX/patches" "$DFIX/mk"
}

# gcode reader

# Good source: assert present, no file-scope define.
write_good_source() {
    cat > "$GFIX/good.cpp" <<'EOF'
#include "gcode_data_source.h"
FileDataSource::FileDataSource(const std::string& p) {
    static_assert(sizeof(off_t) == 8, "off_t must be 64-bit: see mk/rules.mk LFS override");
    fseeko(file_, 0, SEEK_END);
}
EOF
}

write_rules() {
    printf '%s\n' "$1" > "$GFIX/rules.mk"
}

GOOD_RULES='$(OBJ_DIR)/rendering/gcode_data_source.o: CXXFLAGS += -D_FILE_OFFSET_BITS=64'

@test "gcode: a lost override, a lost assert or a define moved into the source fails" {
    write_good_source
    local good="$GFIX/good.cpp" row src rules want
    grep -v static_assert "$good" > "$GFIX/no_assert.cpp"
    { echo '#define _FILE_OFFSET_BITS 64'; cat "$good"; } > "$GFIX/define.cpp"
    { printf '#ifndef _FILE_OFFSET_BITS\n    #define _FILE_OFFSET_BITS 64\n#endif\n'; cat "$good"; } > "$GFIX/guarded.cpp"
    # source|rules.mk|message
    for row in \
        'good|# nothing here|no target-specific' \
        "good|#$GOOD_RULES|no target-specific" \
        'good|$(OBJ_DIR)/rendering/gcode_parser.o: CXXFLAGS += -D_FILE_OFFSET_BITS=64|no target-specific' \
        'good|$(OBJ_DIR)/rendering/gcode_data_source.o: CXXFLAGS += -DSOMETHING_ELSE|no target-specific' \
        "no_assert|$GOOD_RULES|backstop is gone" \
        "define|$GOOD_RULES|does nothing here" \
        "guarded|$GOOD_RULES|does nothing here"; do
        IFS='|' read -r src rules want <<<"$row"
        write_rules "$rules"
        run python3 "$GATE" --only gcode --rules "$GFIX/rules.mk" --source "$GFIX/$src.cpp"
        [ "$status" -eq 1 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# a correct fixture must pass, or the failures above prove nothing

@test "passes on a correct rules + source pair" {
    write_good_source
    write_rules "$GOOD_RULES"
    run python3 "$GATE" --only gcode --rules "$GFIX/rules.mk" --source "$GFIX/good.cpp"
    [ "$status" -eq 0 ]
}

# DRM dumb buffer

# A repo-root fixture whose patch and patches.mk are copies of the real ones.
make_repo() {
    cp "patches/lvgl-drm-mmap64.patch" "$DFIX/patches/"
    cp "mk/patches.mk" "$DFIX/mk/"
}

@test "drm: a patch that is gone, not applied, or no longer adds the define or the assert fails" {
    local patch=patches/lvgl-drm-mmap64.patch row want
    for row in 'deleted|has been dropped' 'unapplied|no apply block' 'no-define|_FILE_OFFSET_BITS' \
        'no-assert|backstop' 'context-only|_FILE_OFFSET_BITS'; do
        want=${row#*|}
        make_repo
        case "${row%%|*}" in
            deleted) rm "$DFIX/$patch" ;;
            unapplied) grep -v 'lvgl-drm-mmap64.patch' mk/patches.mk > "$DFIX/mk/patches.mk" ;;
            no-define) grep -v '_FILE_OFFSET_BITS 64' "$patch" > "$DFIX/$patch" ;;
            no-assert) grep -v '_Static_assert' "$patch" > "$DFIX/$patch" ;;
            # The define is present in the patch text, but the patch no longer adds it.
            context-only) sed 's/^+    #define _FILE_OFFSET_BITS 64/     #define _FILE_OFFSET_BITS 64/' "$patch" > "$DFIX/$patch" ;;
        esac
        run python3 "$GATE" --only drm --repo-root "$DFIX"
        [ "$status" -eq 1 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# source-level regressions in an already-patched tree

# Minimal stand-in for a patched lv_linux_drm.c: the two things that matter are
# where the define sits and whether the assertion survived.
write_source() {
    printf '%s\n' "$1" > "$DFIX/lv_linux_drm.c"
}

PATCHED_SOURCE='/**
 * @file lv_linux_drm.c
 */
#ifndef _FILE_OFFSET_BITS
    #define _FILE_OFFSET_BITS 64
#endif
#include "lv_linux_drm.h"
#include <sys/mman.h>
static int drm_allocate_dumb(void)
{
    _Static_assert(sizeof(off_t) == 8, "off_t must be 64-bit");
    return 0;
}'

@test "passes on a correctly patched source" {
    write_source "$PATCHED_SOURCE"
    run python3 "$GATE" --only drm --drm-source "$DFIX/lv_linux_drm.c"
    [ "$status" -eq 0 ]
}

@test "drm: a patched source with the define below an include, or no assertion, fails" {
    local row want
    for row in 'moved|below the first' 'no-assert|_Static_assert'; do
        want=${row#*|}
        case "${row%%|*}" in
            moved) write_source "$(grep -vE '_FILE_OFFSET_BITS|^#endif' <<<"$PATCHED_SOURCE" |
                sed '/#include "lv_linux_drm.h"/a #define _FILE_OFFSET_BITS 64')" ;;
            no-assert) write_source "$(grep -v '_Static_assert' <<<"$PATCHED_SOURCE")" ;;
        esac
        run python3 "$GATE" --only drm --drm-source "$DFIX/lv_linux_drm.c"
        [ "$status" -eq 1 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# every site

@test "a default run checks every site: a broken gcode rule fails beside a sound DRM patch" {
    make_repo
    mkdir -p "$DFIX/src/rendering"
    printf '# nothing here\n' > "$DFIX/mk/rules.mk"
    printf 'static_assert(sizeof(off_t) == 8, "x");\n' > "$DFIX/src/rendering/gcode_data_source.cpp"
    run python3 "$GATE" --repo-root "$DFIX" --drm-source "$DFIX/none.c"
    [ "$status" -eq 1 ]
    contains "no target-specific" "$output"
    contains "✓ DRM dumb-buffer mmap uses a 64-bit file offset" "$output"
}
