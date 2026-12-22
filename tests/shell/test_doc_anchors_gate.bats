#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the qc_doc_anchors gate: a doc citing a scope that does not
# resolve is reported (and fails in strict mode); a doc whose citations all
# resolve passes; the gate is wired into the quality checks.

load helpers

setup() {
    ROOT="$BATS_TEST_DIRNAME/../../"
    DOCS="$BATS_TEST_TMPDIR/docs"
    mkdir -p "$DOCS"
    printf 'See `src/zz_missing_fixture.cpp#nothing`.\n' > "$DOCS/bad.md"
    printf 'See `scripts/doc_anchors.py#main`.\n' > "$DOCS/good.md"
}

run_gate() {
    run bash -c 'cd "$1" && QC_TMP="$2" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$ROOT" "$BATS_TEST_TMPDIR"
}

# A throwaway repo holding the scripts and one doc that cites src/widget.cpp, so
# the gate's doc selection runs against a tree it can change freely.
make_cited_repo() {
    REPO="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$REPO/src" "$REPO/docs/devel"
    cp -r "$ROOT/scripts" "$REPO/scripts"
    printf 'int open_widget() { return 1; }\n' > "$REPO/src/widget.cpp"
    printf 'int other() { return 2; }\n' > "$REPO/src/uncited.cpp"
    printf 'Opening is `src/widget.cpp#open_widget`.\n' > "$REPO/docs/devel/WIDGETS.md"
    git -C "$REPO" init -q -b main
    git -C "$REPO" add -A
    git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm base
}

# The gate at commit time, with $1 staged (newline-separated).
run_staged_gate() {
    run bash -c 'cd "$1" && QC_TMP="$2" STAGED_ONLY=true QC_STAGED_ALL="$3" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$REPO" "$BATS_TEST_TMPDIR" "$1"
}

@test "commit: renaming a function an untouched doc cites fails the gate" {
    make_cited_repo
    sed -i 's/open_widget/show_widget/' "$REPO/src/widget.cpp"
    run_staged_gate "src/widget.cpp"
    [ "$status" -eq 1 ] || fail "a broken citation in an untouched doc must fail: $output"
    [[ "$output" == *"docs/devel/WIDGETS.md"* ]] || fail "$output"
    [[ "$output" == *"open_widget"* ]]
}

# A doc that cites widget.cpp and also holds a citation into a file that is gone.
add_unrelated_broken_citation() {
    printf 'Also `src/gone.cpp#vanished`.\n' >> "$REPO/docs/devel/WIDGETS.md"
    git -C "$REPO" -c user.email=t@t -c user.name=t commit -qam "doc with a stale citation"
}

