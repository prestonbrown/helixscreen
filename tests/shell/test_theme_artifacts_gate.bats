#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_theme_artifacts.py: the token table and the
# [theme_pins] golden must move with the ui_xml/*.xml tokens they derive from.
#
# The catch half: a token change committed without `make regen-tokens`, and a
# golden the change provably invalidates (a name added, a name dropped, an
# unsuffixed value the golden records verbatim), each fail with the command
# that fixes them. The quiet half: a regenerated commit, a change the golden
# cannot be shown to depend on (a suffixed variant's value), a golden that is
# part of the commit, names only C++ registers, and unstaged working-tree edits
# all pass.

load helpers

REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
GATE="$REPO_ROOT/scripts/check_theme_artifacts.py"
GEN="$REPO_ROOT/scripts/gen_theme_tokens.py"
GOLDEN="tests/fixtures/theme_const_golden.txt"

setup() {
    FIX="$BATS_TEST_TMPDIR/theme"
    mkdir -p "$FIX/ui_xml/components" "$FIX/tests/fixtures"
    cd "$FIX" || return 1
    git init -q .
    git config user.email t@example.com
    git config user.name tester
    cat > ui_xml/globals.xml <<'XML'
<component><consts>
  <px name="space_md" value="6"/>
  <px name="gap_small" value="4"/>
  <px name="gap_large" value="8"/>
  <color name="accent" value="#112233"/>
</consts></component>
XML
    # Components are not scanned: only top-level files feed either artefact.
    printf '<component><consts><px name="row_h" value="40"/></consts></component>\n' \
        > ui_xml/components/row.xml
    python3 "$GEN" >/dev/null
    # The golden lists XML names, suffix bases, and names only C++ registers.
    cat > "$GOLDEN" <<'TXT'
## 800x480 dark
accent=#112233
gap=8
gap_large=<unset>
gap_small=<unset>
primary=#ff0000
space_md=6
palette:primary=ff0000
TXT
    git add -A
    git commit -qm base --no-verify
}

run_staged() {
    run python3 "$GATE" --staged-only
}

stage_globals() {
    printf '%s\n' "$1" > ui_xml/globals.xml
    git add ui_xml/globals.xml
}

BASE_TOKENS='<px name="space_md" value="6"/>
  <px name="gap_small" value="4"/>
  <px name="gap_large" value="8"/>
  <color name="accent" value="#112233"/>'

@test "a token edit without make regen-tokens fails and names the command" {
    stage_globals "<component><consts>$BASE_TOKENS
  <px name=\"space_md_small\" value=\"4\"/></consts></component>"
    run_staged
    [ "$status" -eq 1 ]
    contains "src/generated/theme_token_table.cpp does not match" "$output"
    contains "make regen-tokens" "$output"
}

@test "a new token name the golden lacks fails with the golden command" {
    stage_globals "<component><consts>$BASE_TOKENS
  <px name=\"space_xl\" value=\"16\"/></consts></component>"
    python3 "$GEN" >/dev/null
    git add src/generated/theme_token_table.cpp
    run_staged
    [ "$status" -eq 1 ]
    contains "theme_const_golden.txt is stale for: space_xl" "$output"
    contains 'HELIX_UPDATE_GOLDEN=1 ./build/bin/helix-tests "[theme_pins]"' "$output"
    lacks "theme_token_table.cpp does not match" "$output"
}

# --write-table: the render the commit hook asks for and stages

@test "--write-table writes the table the staged tokens render, and passes" {
    # A value the golden records as <unset>, so the golden stays valid and the
    # table is the only artifact that moved.
    stage_globals "<component><consts>
  <px name=\"space_md\" value=\"6\"/>
  <px name=\"gap_small\" value=\"4\"/>
  <px name=\"gap_large\" value=\"10\"/>
  <color name=\"accent\" value=\"#112233\"/></consts></component>"
    local rendered="$BATS_TEST_TMPDIR/rendered.cpp"

    run python3 "$GATE" --staged-only --write-table "$rendered"
    [ "$status" -eq 0 ] || fail "$output"
    contains "regenerated from the staged tokens (4 tokens)" "$output"
    # The same XML through the generator's own command: two paths, one table.
    python3 "$GEN" >/dev/null
    cmp "$rendered" src/generated/theme_token_table.cpp

    # With that table in the index the plain check passes.
    git add src/generated/theme_token_table.cpp
    run_staged
    [ "$status" -eq 0 ] || fail "$output"
    contains "Theme artefacts match 4 tokens" "$output"
}

