#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for check_doc_refs.py --devel: the docs/devel dead-path and
# dead-link gate added for the architecture overhaul.

load helpers

setup() {
    CHECK="$BATS_TEST_DIRNAME/../../scripts/check_doc_refs.py"
    FIX="$BATS_TEST_TMPDIR/devel"
    mkdir -p "$FIX"
}

@test "devel: clean doc with file ref, :line ref, and live link passes" {
    mkdir -p "$BATS_TEST_TMPDIR/src"
    # The `:42` suffix names a line; the gate strips it and checks the file.
    for i in $(seq 50); do echo "line $i"; done > "$BATS_TEST_TMPDIR/src/zz_fixture_real.cpp"
    cat > "$FIX/good.md" <<'EOF'
See `src/zz_fixture_real.cpp` and `src/zz_fixture_real.cpp:42` and
[the other doc](other.md). Glob `src/*.cpp` and `<placeholder>` are skipped.
EOF
    echo x > "$FIX/other.md"
    run python3 "$CHECK" --devel "$FIX/good.md"
    [ "$status" -eq 0 ]
}

@test "devel: dead file path fails with file:line report" {
    cat > "$FIX/bad.md" <<'EOF'
Cites `src/zz_fixture_missing_thing.cpp` which does not exist.
EOF
    run python3 "$CHECK" --devel "$FIX/bad.md"
    [ "$status" -eq 1 ]
    [[ "$output" == *"zz_fixture_missing_thing.cpp"* ]]
}

@test "devel: dead relative markdown link fails" {
    echo x > "$FIX/target.md"
    cat > "$FIX/badlink.md" <<'EOF'
See [gone](nope.md) and [anchor ok](target.md#section).
EOF
    run python3 "$CHECK" --devel "$FIX/badlink.md"
    [ "$status" -eq 1 ]
    [[ "$output" == *"nope.md"* ]]
}

make_patch_fixture() {
    # A scratch tree shaped like the repo's patch shelf: one wired LVGL patch
    # with a creation hunk and a modification hunk.
    mkdir -p "$BATS_TEST_TMPDIR/patches" "$BATS_TEST_TMPDIR/mk"
    cat > "$BATS_TEST_TMPDIR/patches/zz_creates.patch" <<'EOF'
diff --git a/src/zz_patch_created.h b/src/zz_patch_created.h
new file mode 100644
--- /dev/null
+++ b/src/zz_patch_created.h
@@ -0,0 +1 @@
+int zz_patch_created(void);
diff --git a/src/zz_modified_not_created.h b/src/zz_modified_not_created.h
--- a/src/zz_modified_not_created.h
+++ b/src/zz_modified_not_created.h
@@ -1 +1 @@
-old
+new
EOF
    printf '$(Q)$(APPLY_PATCH) $(LVGL_DIR) $(PATCH_DIR)/zz_creates.patch "fixture patch"\n' \
        > "$BATS_TEST_TMPDIR/mk/patches.mk"
}

# A miniature tree holding the three sources of truth the counts check reads:
# three filament systems, 101 listed printers (one hidden), two theme presets.
make_counts_fixture() {
    REPO="$BATS_TEST_TMPDIR/countsrepo"
    mkdir -p "$REPO/include" "$REPO/assets/config/themes/defaults" "$REPO/docs/user"
    cat > "$REPO/include/ams_types.h" <<'H'
inline constexpr AmsTypeTraits kAmsTypeTraits[] = {
    {AmsType::NONE, "None", "", "unknown", "", AmsBufferRows::None, nullptr},
    {AmsType::AFC, "AFC", "AFC (Armored Turtle)", "afc", "AFC", AmsBufferRows::UnitBuffer,
     TR_NOOP("AFC buffer")},
    {AmsType::QIDI_BOX, "QIDI Box", "QIDI Box", "qidi_box", "qidi_box", AmsBufferRows::None,
     nullptr},
    {AmsType::TOOL_CHANGER, "Tool Changer", "Tool Changer", "tool_changer", "toolchanger",
     AmsBufferRows::None, nullptr},
};
H
    python3 -c "
import json
p = [{'id': 'p%d' % i} for i in range(101)] + [{'id': 'hidden', 'show_in_list': False}]
json.dump({'printers': p}, open('$REPO/assets/config/printer_database.json', 'w'))"
    echo '{}' > "$REPO/assets/config/themes/defaults/a.json"
    echo '{}' > "$REPO/assets/config/themes/defaults/b.json"
    cat > "$REPO/README.md" <<'MD'
- **Multi-material** — 3 filament systems: AFC, QIDI Box, and tool changers
- Over 100 printers, light/dark themes with 2 presets
| Multi-Material | 3 filament systems |
MD
    cd "$REPO"
}

