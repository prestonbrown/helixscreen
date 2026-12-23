#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for the two gates that keep tools/xml-linter/schema/schema.json
# in step with the inputs `make regen-xml-schema` extracts from:
# scripts/qc/xml_schema.sh, the refresh a commit runs, and scripts/qc/xml_linter.sh,

QC="scripts/qc/xml_linter.sh"
QS="scripts/qc/xml_schema.sh"

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    FIX="${BATS_TEST_TMPDIR:-$(mktemp -d)}/schema_fix"
    build_fixture
}

build_fixture() {
    rm -rf "$FIX"
    mkdir -p "$FIX/ui_xml" "$FIX/tools/xml-linter/schema" "$FIX/src/ui" "$FIX/src/ui/components" \
             "$FIX/src/system" "$FIX/assets/config/themes/defaults"
    ln -s "$REPO_ROOT/tools/xml-linter/src" "$FIX/tools/xml-linter/src"

    cat > "$FIX/ui_xml/t.xml" <<'EOF'
<component>
  <view extends="lv_obj" style_pad_all="#probe_token"/>
</component>
EOF

    python3 - "$REPO_ROOT/tools/xml-linter/schema/schema.json" "$FIX" <<'PY'
import json, sys
src, out = sys.argv[1], sys.argv[2]
d = json.load(open(src))
base = sorted(c for c in d["runtime_constants"] if c != "probe_token")
d["runtime_constants"] = base
json.dump(d, open(out + "/base.json", "w"), indent=2)
d["runtime_constants"] = sorted(base + ["probe_token"])
json.dump(d, open(out + "/with_probe.json", "w"), indent=2)
PY

    printf 'regen-xml-schema:\n\t@cp "$$(cat .regen_source)" tools/xml-linter/schema/schema.json\n' \
        > "$FIX/Makefile"

    cat > "$FIX/run_block.sh" <<'EOF'
#!/bin/bash
# shellcheck disable=SC1090
. "$REPO_ROOT/scripts/qc/_lib.sh"
QC_TMP="$(mktemp -d)"
# shellcheck disable=SC1090
. "$REPO_ROOT/$QS"
# shellcheck disable=SC1090
. "$REPO_ROOT/$QC"
rc=0
"$GATE" || rc=$?
echo "BLOCK_EXIT_CODE=$rc"
rm -rf "$QC_TMP"
EOF

    git -C "$FIX" init -q
    git -C "$FIX" config user.email t@example.invalid
    git -C "$FIX" config user.name "Test"
    [ -d "$FIX/.git" ] || fail "fixture repo was not created"
}

# Commit $1 as the snapshot, and point `make regen-xml-schema` at $2.
seed_committed_schema() {
    cp "$FIX/$1" "$FIX/tools/xml-linter/schema/schema.json"
    printf '%s\n' "$2" > "$FIX/.regen_source"
    git -C "$FIX" add ui_xml/t.xml tools/xml-linter/schema/schema.json Makefile
    git -C "$FIX" commit -qm seed
}

# Run the lint in the fixture. $1 = AUTO_FIX, $2 = STAGED_ONLY
# (both default true, the pre-commit invocation).
run_block() {
    GATE=qc_xml_linter run_gate "${1:-true}" "${2:-true}"
}

# Run the refresh a commit runs, the same way: no lint in front of it.
run_refresh() {
    GATE=qc_xml_schema run_gate "${1:-true}" "${2:-true}"
}

run_gate() {
    run bash -c "cd '$FIX' && REPO_ROOT='$REPO_ROOT' QC='$QC' QS='$QS' GATE='$GATE' \
        AUTO_FIX='$1' STAGED_ONLY='$2' bash run_block.sh"
}

block_exit_code() {
    printf '%s\n' "$output" | sed -n 's/^BLOCK_EXIT_CODE=//p'
}

output_has() {
    printf '%s\n' "$output" | grep -q "$1"
}

schema_is_staged() {
    git -C "$FIX" diff --cached --name-only | grep -qx 'tools/xml-linter/schema/schema.json'
}

# An ordinary widget .cpp, plus the line in $2 when one is given.
write_cpp() {
    local path="$1" extra="${2:-}"
    printf 'void helper_%s(void* p) { use(p); }\n' "$$" > "$FIX/$path"
    if [ -n "$extra" ]; then
        printf '%s\n' "$extra" >> "$FIX/$path"
    fi
    git -C "$FIX" add "$path"
}

WIDGET_REG='static void reg(void) { lv_xml_register_widget("my_widget", my_create, lv_xml_obj_apply); }'

stage_const_add() {
    cat > "$FIX/ui_xml/t.xml" <<'EOF'
<component>
  <consts>
    <px name="fresh" value="3"/>
  </consts>
  <view extends="lv_obj" style_pad_all="#probe_token"/>
</component>
EOF
    git -C "$FIX" add ui_xml/t.xml
}

stage_schema_input() {
    case "$1" in
        widget) write_cpp src/ui/widget.cpp "$WIDGET_REG" ;;
        widget_removed)
            write_cpp src/ui/widget.cpp "$WIDGET_REG"
            git -C "$FIX" commit -qm "add widget"
            write_cpp src/ui/widget.cpp ;;
        const)
            write_cpp src/system/theme_bits.cpp \
                'void f(void) { lv_xml_register_const(scope, "probe_token", "4"); }' ;;
        tools_mk)
            mkdir -p "$FIX/mk"
            printf '# extractor args\n' > "$FIX/mk/tools.mk"
            git -C "$FIX" add mk/tools.mk ;;
        theme_default)
            printf '{"dark": {"card_bg": "#101010"}}\n' \
                > "$FIX/assets/config/themes/defaults/probe.json"
            git -C "$FIX" add assets/config/themes/defaults/probe.json ;;
        engine_pointer)
            # The engine is a gitlink: its files never appear in the
            # superproject index, only the pointer does.
            mkdir -p "$FIX/lib/helix-xml"
            git -C "$FIX/lib/helix-xml" init -q
            git -C "$FIX/lib/helix-xml" config user.email t@example.invalid
            git -C "$FIX/lib/helix-xml" config user.name "Test"
            printf 'a\n' > "$FIX/lib/helix-xml/f.c"
            git -C "$FIX/lib/helix-xml" add f.c
            git -C "$FIX/lib/helix-xml" commit -qm one
            git -C "$FIX" add lib/helix-xml 2>/dev/null
            git -C "$FIX" commit -qm "add engine pointer"
            printf 'b\n' >> "$FIX/lib/helix-xml/f.c"
            git -C "$FIX/lib/helix-xml" commit -qam two
            git -C "$FIX" add lib/helix-xml 2>/dev/null
            # Guard: without a real gitlink in the index this proves nothing.
            git -C "$FIX" diff --cached --name-only | grep -qx 'lib/helix-xml' ;;
    esac
}

@test "a snapshot regeneration rewrites is reported stale and blocks" {
    seed_committed_schema base.json with_probe.json
    run_block false false

    [ "$(block_exit_code)" = "1" ]
    output_has "was stale"
}

@test "an added const definition refreshes the snapshot and stages it, referenced or not" {
    # Nothing references "fresh", so a lint against the stale snapshot passes
    # and cannot ask for a regeneration. The staged diff can.
    seed_committed_schema base.json with_probe.json
    stage_const_add

    run_refresh true true

    [ "$(block_exit_code)" = "0" ] || fail "$output"
    output_has "Regenerated and staged"
    schema_is_staged
    refute output_has "helix-xml-linter"
}

@test "the refresh stages nothing behind a snapshot that carries unstaged edits" {
    seed_committed_schema base.json with_probe.json
    stage_const_add
    printf '\n' >> "$FIX/tools/xml-linter/schema/schema.json"

    run_refresh true true

    [ "$(block_exit_code)" = "1" ] || fail "$output"
    output_has "was stale"
    refute schema_is_staged
}

@test "every schema input from outside the XML reaches the commit's refresh" {
    local input
    for input in widget widget_removed const tools_mk theme_default engine_pointer; do
        build_fixture
        seed_committed_schema with_probe.json with_probe.json
        stage_schema_input "$input"
        run_refresh true true
        [ "$(block_exit_code)" = "0" ] || fail "$input: exit $(block_exit_code): $output"
        output_has "Refreshing the XML linter's schema snapshot" || fail "$input never reached the refresh"
        output_has "Schema snapshot is current" || fail "$input: $output"
        refute schema_is_staged
    done
}

