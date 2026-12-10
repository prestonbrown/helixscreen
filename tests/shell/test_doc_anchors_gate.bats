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

@test "strict: an unresolvable citation fails and names the doc" {
    export QC_DOC_ANCHORS_STRICT=1 QC_DOC_ANCHORS_PATHS="$DOCS/bad.md"
    run_gate
    [ "$status" -eq 1 ]
    [[ "$output" == *"zz_missing_fixture.cpp"* ]] || fail "$output"
    lacks "advisory" "$output"
}

@test "report-only: the same finding is printed and the gate passes" {
    export QC_DOC_ANCHORS_STRICT=0 QC_DOC_ANCHORS_PATHS="$DOCS/bad.md"
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == *"zz_missing_fixture.cpp"* ]] || fail "finding not printed"
    [[ "$output" == *"Report only"* ]]
}

@test "a doc whose citations resolve passes even in strict mode" {
    export QC_DOC_ANCHORS_STRICT=1 QC_DOC_ANCHORS_PATHS="$DOCS/good.md"
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == *"resolves"* ]]
}

@test "qc_doc_anchors is wired into the quality checks and triggers on docs and code" {
    grep -q ' qc_doc_anchors ' "$ROOT/scripts/quality-checks.sh"
    run qc_trigger doc_anchors
    [ "$status" -eq 0 ]
    [[ "docs/devel/THREADING.md" =~ $output ]] || fail "docs not in the trigger"
    [[ "src/printer/printer_state.cpp" =~ $output ]]
}

@test "strict by default: a broken citation fails with no setting" {
    unset QC_DOC_ANCHORS_STRICT
    export QC_DOC_ANCHORS_PATHS="$DOCS/bad.md"
    run_gate
    [ "$status" -eq 1 ] || fail "the default must be strict"
    [[ "$output" == *"current name"* ]]
}

@test "commit: a commit that stages no markdown checks nothing and passes" {
    unset QC_DOC_ANCHORS_PATHS QC_DOC_ANCHORS_STRICT
    run bash -c 'cd "$1" && QC_TMP="$2" STAGED_ONLY=true QC_STAGED_ALL="src/zz_uncited_fixture.cpp" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$ROOT" "$BATS_TEST_TMPDIR"
    [ "$status" -eq 0 ] || fail "no staged docs must pass"
    [[ "$output" == *"no changed docs"* ]]
}

@test "commit: only the staged docs are checked" {
    unset QC_DOC_ANCHORS_PATHS QC_DOC_ANCHORS_STRICT
    run bash -c 'cd "$1" && QC_TMP="$2" STAGED_ONLY=true QC_STAGED_ALL="$3" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$ROOT" "$BATS_TEST_TMPDIR" "$DOCS/bad.md"
    [ "$status" -eq 1 ] || fail "a staged broken doc must fail"
    [[ "$output" == *"zz_missing_fixture.cpp"* ]]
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

@test "commit: an edit that keeps the cited name passes" {
    make_cited_repo
    printf 'int open_widget() { return 7; }\n' > "$REPO/src/widget.cpp"
    run_staged_gate "src/widget.cpp"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "commit: deleting a cited file fails the gate" {
    make_cited_repo
    rm "$REPO/src/widget.cpp"
    run_staged_gate "src/widget.cpp"
    [ "$status" -eq 1 ] || fail "a deleted cited file must fail: $output"
    [[ "$output" == *"no such file"* ]]
}

@test "commit: touching a file no doc cites adds no docs" {
    make_cited_repo
    sed -i 's/other/renamed/' "$REPO/src/uncited.cpp"
    run_staged_gate "src/uncited.cpp"
    [ "$status" -eq 0 ]
    [[ "$output" == *"no changed docs"* ]] || fail "$output"
}

@test "full run: a rename committed on a branch fails in the untouched doc" {
    make_cited_repo
    git -C "$REPO" checkout -q -b work
    sed -i 's/open_widget/show_widget/' "$REPO/src/widget.cpp"
    git -C "$REPO" -c user.email=t@t -c user.name=t commit -qam rename
    run bash -c 'cd "$1" && QC_TMP="$2" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors_select && printf "%s\n" "$QC_DA_WHOLE"' _ "$REPO" "$BATS_TEST_TMPDIR"
    [[ "$output" == *"docs/devel/WIDGETS.md"* ]] || fail "the citing doc is not selected: $output"
}

@test "full run: a branch with no changes selects nothing and passes" {
    make_cited_repo
    git -C "$REPO" checkout -q -b work
    run bash -c 'cd "$1" && QC_TMP="$2" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$REPO" "$BATS_TEST_TMPDIR"
    [ "$status" -eq 0 ] || fail "$output"
    [[ "$output" == *"no changed docs"* ]] || fail "$output"
}

# A doc that cites widget.cpp and also holds a citation into a file that is gone.
add_unrelated_broken_citation() {
    printf 'Also `src/gone.cpp#vanished`.\n' >> "$REPO/docs/devel/WIDGETS.md"
    git -C "$REPO" -c user.email=t@t -c user.name=t commit -qam "doc with a stale citation"
}

@test "commit: a broken citation unrelated to the staged files is not reported" {
    make_cited_repo
    add_unrelated_broken_citation
    printf 'int open_widget() { return 7; }\n' > "$REPO/src/widget.cpp"
    run_staged_gate "src/widget.cpp"
    [ "$status" -eq 0 ] || fail "an unrelated citation failed the commit: $output"
}

@test "full run: the same unrelated broken citation is reported" {
    make_cited_repo
    add_unrelated_broken_citation
    git -C "$REPO" checkout -q -b work
    printf 'int open_widget() { return 7; }\n' > "$REPO/src/widget.cpp"
    git -C "$REPO" -c user.email=t@t -c user.name=t commit -qam edit
    run bash -c 'cd "$1" && QC_TMP="$2" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$REPO" "$BATS_TEST_TMPDIR"
    [ "$status" -eq 1 ] || fail "$output"
    [[ "$output" == *"src/gone.cpp"* ]] || fail "$output"
}

@test "commit: a git mv of a cited file fails, staged for real" {
    make_cited_repo
    git -C "$REPO" mv src/widget.cpp src/gadget.cpp
    run bash -c 'cd "$1" && STAGED_ONLY=true && eval "$(sed -n "/^QC_STAGED_ALL=\"\"/,/^fi/p" "$3/scripts/quality-checks.sh")" && QC_TMP="$2" && . scripts/qc/_lib.sh && . scripts/qc/doc_anchors.sh && qc_doc_anchors' _ "$REPO" "$BATS_TEST_TMPDIR" "$ROOT"
    [ "$status" -eq 1 ] || fail "a renamed cited file must fail: $output"
    [[ "$output" == *"docs/devel/WIDGETS.md"* ]] || fail "$output"
}

@test "a doc outside the agent-facing set is selected when it cites a changed file" {
    make_cited_repo
    mkdir -p "$REPO/assets/images/x" "$REPO/docs/devel/plans"
    printf 'Logo in `src/widget.cpp#open_widget`.\n' > "$REPO/assets/images/x/README.md"
    printf 'Plan cites `src/widget.cpp#open_widget`.\n' > "$REPO/docs/devel/plans/P.md"
    git -C "$REPO" add -A
    run bash -c 'cd "$1" && python3 scripts/doc_anchors.py --citing src/widget.cpp' _ "$REPO"
    [ "$status" -eq 0 ]
    contains "assets/images/x/README.md" "$output"
    lacks "plans/P.md" "$output"
}

@test "a selection that crashes fails the gate instead of selecting no docs" {
    make_cited_repo
    sed -i '1i import zz_module_that_does_not_exist' "$REPO/scripts/check_doc_refs.py"
    printf 'int open_widget() { return 7; }\n' > "$REPO/src/widget.cpp"
    run_staged_gate "src/widget.cpp"
    [ "$status" -eq 1 ] || fail "a crashed selection passed the gate: $output"
    contains "could not select" "$output"
}

@test "commit: renaming a heading another doc cites fails the gate" {
    make_cited_repo
    printf '# Widgets\n' > "$REPO/docs/devel/GUIDE.md"
    printf 'See `docs/devel/GUIDE.md#Widgets`.\n' > "$REPO/docs/devel/OTHER.md"
    git -C "$REPO" add -A
    git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm guide
    printf '# Gadgets\n' > "$REPO/docs/devel/GUIDE.md"
    run_staged_gate "docs/devel/GUIDE.md"
    [ "$status" -eq 1 ] || fail "a renamed heading passed: $output"
    contains "OTHER.md" "$output"
}
