#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_growth_ratchets.py (prestonbrown/helixscreen#1945):
# from its fork point a branch may not add a global accessor call inside a class
# that already receives that dependency, or add a static active-instance pointer,
# and a branch that grows a C++ file past the size cap is warned (exit 3,
# ratchet.WARN_EXIT). Each ratchet is proven to report the shape it guards and to
# stay quiet on the idioms beside it.

load helpers

GATE="$BATS_TEST_DIRNAME/../../scripts/check_growth_ratchets.py"
CAP=1500

setup() {
    REPO="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    mkdir -p "$REPO/src/ui" "$REPO/include" "$REPO/tests/unit"
    git -C "$REPO" init -q -b main
    git -C "$REPO" config user.email t@example.com
    git -C "$REPO" config user.name t
    lines $((CAP + 10)) > "$REPO/src/big.cpp"
    lines 100 > "$REPO/src/small.cpp"
    cat > "$REPO/include/panel.h" <<'EOF'
class Panel {
  public:
    explicit Panel(helix::PrinterState& ps, IMoonrakerAPI* api);
    void refresh();
    static void on_clicked(lv_event_t* e);
    int inline_api() { return api_ != nullptr; }
  private:
    helix::PrinterState& ps_;
    IMoonrakerAPI* api_;
};
class Plain {
  public:
    void refresh();
};
EOF
    cat > "$REPO/src/ui/panel.cpp" <<'EOF'
Panel::Panel(helix::PrinterState& ps, IMoonrakerAPI* api) : ps_(ps), api_(api) {}
void Panel::refresh() {
    ps_.touch();
}
void Panel::on_clicked(lv_event_t* e) {
    (void)e;
}
void Plain::refresh() {
}
static void helper() {
}
EOF
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm base
    BASE=$(git -C "$REPO" rev-parse HEAD)
    git -C "$REPO" checkout -qb feature
}

lines() {
    local i
    for ((i = 1; i <= $1; i++)); do echo "int v$i;"; done
}

commit_all() {
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm "$1" ${2:+-m "$2"}
}

ratchets() {
    run python3 "$GATE" --root "$REPO" --base "$BASE"
}

# inject_in <file> <header> <line>: $3 as the first line of the body of the
# function in <file> whose header starts with $2.
inject_in() {
    python3 - "$1" "$2" "$3" <<'EOF'
import sys
path, head, line = sys.argv[1:]
s = open(path).read()
i = s.index("{", s.index(head))
open(path, "w").write(s[:i + 1] + "\n    " + line + s[i + 1:])
EOF
}

# Inserts $2 as the first line of the body of the function whose header starts with $1.
inject() {
    inject_in "$REPO/src/ui/panel.cpp" "$1" "$2"
}

# --- the fork point ---------------------------------------------------------

# The checkout CI makes for a pull request: its merge commit fetched at depth 2,
# detached, with no branch of the base in the clone.
pr_checkout() { # <dir>
    local merge
    merge=$(git -C "$REPO" commit-tree "$(git -C "$REPO" rev-parse HEAD^{tree})" \
        -p main -p HEAD -m "Merge PR")
    git -C "$REPO" update-ref refs/pull/1/merge "$merge"
    git init -q "$1"
    git -C "$1" fetch -q --depth 2 "file://$REPO" +refs/pull/1/merge:refs/remotes/pull/1/merge
    git -C "$1" checkout -q --detach refs/remotes/pull/1/merge
}

@test "a shallow pull-request checkout refuses until its base is named, then measures the PR" {
    inject "void Panel::refresh()" "get_printer_state().touch();"
    commit_all "grow"
    pr_checkout "$BATS_TEST_TMPDIR/pr"
    run python3 "$GATE" --root "$BATS_TEST_TMPDIR/pr" --base auto
    [ "$status" -eq 1 ]
    contains "no fork point to measure from" "$output"
    git -C "$BATS_TEST_TMPDIR/pr" update-ref refs/remotes/origin/main HEAD^1
    run python3 "$GATE" --root "$BATS_TEST_TMPDIR/pr" --base auto
    [ "$status" -eq 1 ]
    contains "❌ src/ui/panel.cpp: get_printer_state()" "$output"
}

# --- global access beside an injected dependency ------------------------------

@test "get_printer_state() in a member of a class that receives PrinterState fails" {
    inject "void Panel::refresh()" "get_printer_state().touch();"
    commit_all "reach for the global"
    ratchets
    [ "$status" -eq 1 ]
    contains "src/ui/panel.cpp: get_printer_state() inside a class that receives PrinterState grew 0 -> 1" "$output"
}

# Rebases BASE onto a commit holding the current changes, so the next commit is
# the branch under test.
rebase_here() {
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm "${1:-base}"
    BASE=$(git -C "$REPO" rev-parse HEAD)
}

# --- one bare name, two classes -------------------------------------------------

# A second class named Panel, in namespace other and in its own files. It does
# not receive the dependency. `qualified` defines its method with the full
# name at global scope instead of inside a namespace block.
namesake() {
    cat > "$REPO/include/other_panel.h" <<'EOF'
namespace other {
class Panel {
  public:
    void refresh();
};
}  // namespace other
EOF
    if [ "${1:-}" = qualified ]; then
        cat > "$REPO/src/ui/other_panel.cpp" <<'EOF'
void other::Panel::refresh() {
}
EOF
    else
        cat > "$REPO/src/ui/other_panel.cpp" <<'EOF'
namespace other {
void Panel::refresh() {
}
}  // namespace other
EOF
    fi
    rebase_here "a namesake"
}

@test "global access in a static member (inline or out-of-line), a free function, a lambda outside the class, a class without the parameter, or a comment is not counted" {
    inject "void Panel::on_clicked(" "get_printer_state().touch();"
    sed -i.bak 's/^    static void on_clicked(lv_event_t\* e);/    static void on_clicked(lv_event_t* e);\n    static void inline_cb() { get_printer_state().touch(); }/' "$REPO/include/panel.h"
    rm "$REPO/include/panel.h.bak"
    grep -q inline_cb "$REPO/include/panel.h"
    inject "static void helper()" "get_moonraker_api(); auto cb = [] { get_printer_state(); };"
    inject "void Plain::refresh()" "get_printer_state().touch(); // not get_moonraker_api()"
    inject "void Panel::refresh()" "// get_printer_state() is the global; spdlog::info(\"get_moonraker_api()\");"
    commit_all "quiet shapes"
    ratchets
    [ "$status" -eq 0 ]
}

# --- static active-instance pointers ------------------------------------------

@test "a static active-instance member in a class fails" {
    sed -i.bak 's/^    IMoonrakerAPI\* api_;/    IMoonrakerAPI* api_;\n    static Panel* active_instance_;/' "$REPO/include/panel.h"
    rm "$REPO/include/panel.h.bak"
    commit_all "static pointer"
    ratchets
    [ "$status" -eq 1 ]
    contains "static active-instance pointers grew by 1 (include/panel.h: active_instance_)" "$output"
}

@test "an out-of-line definition, an accessor, a local, a singleton slot, a C string and a test file are not counted" {
    cat > "$REPO/src/ui/quiet.cpp" <<'EOF'
Panel* Panel::active_instance_ = nullptr;
static Panel* get_active_instance();
static DisplayManager* s_instance = nullptr;
static const char* s_current_tag = nullptr;
class Row {
    static Panel* current_panel_;
};
void f() {
    Panel* active = nullptr;
    Panel* current_ = nullptr;
    return *s_active_;
}
// static Panel* s_active_;
EOF
    printf 'static Panel* s_active_ = nullptr;\n' > "$REPO/tests/unit/test_panel.cpp"
    commit_all "quiet shapes"
    ratchets
    [ "$status" -eq 0 ]
    contains "active-instance pointers +0" "$output"
}

# --- widget validity ban ----------------------------------------------------

@test "each banned validity call fails, in src, include and tests, even with no branch work" {
    printf 'bool a(lv_obj_t* o) { return lv_obj_is_valid(o); }\n' > "$REPO/src/ui/v.cpp"
    printf 'bool b(lv_obj_t* o) { return lv_obj_is_in_widget_tree(o); }\n' > "$REPO/include/v.h"
    printf 'bool c(lv_obj_t* o) { return lv_obj_is_valid(o); }\n' > "$REPO/tests/unit/v.cpp"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm "calls already there"
    BASE=$(git -C "$REPO" rev-parse HEAD)
    ratchets
    [ "$status" -eq 1 ]
    contains "src/ui/v.cpp:1: lv_obj_is_valid()" "$output"
    contains "include/v.h:1: lv_obj_is_in_widget_tree()" "$output"
    contains "tests/unit/v.cpp:1: lv_obj_is_valid()" "$output"
}

@test "a banned name in a comment, a string or a longer name, or outside the C++ roots, passes" {
    cat > "$REPO/src/ui/quiet.cpp" <<'EOF'
// lv_obj_is_valid(old) cannot tell a reused address
const char* s = "lv_obj_is_in_widget_tree(x)";
bool my_lv_obj_is_valid(lv_obj_t* o);
EOF
    mkdir -p "$REPO/lib/lvgl"
    printf 'bool c(lv_obj_t* o) { return lv_obj_is_valid(o); }\n' > "$REPO/lib/lvgl/l.cpp"
    commit_all "quiet shapes"
    ratchets
    [ "$status" -eq 0 ]
}

# --- bare modal factory ban ---------------------------------------------------

@test "the bare Modal::show factory fails in app code, in every spelling, even with no branch work" {
    cat > "$REPO/src/ui/m.cpp" <<'EOF2'
void a() { Modal::show("a_modal"); }
void b(const std::string& n) { Modal::show(n.c_str()); }
void c(const char* name) { helix::ui::modal_show(name, attrs); }
EOF2
    printf 'inline void d() { Modal::show( "d_modal"); }\n' > "$REPO/include/m.h"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm "calls already there"
    BASE=$(git -C "$REPO" rev-parse HEAD)
    ratchets
    [ "$status" -eq 1 ]
    contains "src/ui/m.cpp:1:" "$output"
    contains "src/ui/m.cpp:2:" "$output"
    contains "src/ui/m.cpp:3:" "$output"
    contains "include/m.h:1:" "$output"
}

@test "an instance show, an owned show, a comment, a string and a test file pass the factory ban" {
    cat > "$REPO/src/ui/quiet_modal.cpp" <<'EOF2'
// Modal::show("x") has no owner
const char* s = "Modal::show(\"y\")";
bool MyModal::open(lv_obj_t* parent) { return Modal::show(parent, attrs.data()); }
lv_obj_t* d = helix::ui::ComponentModal::show_owned("z_modal");
EOF2
    printf 'void t() { Modal::show("t_modal"); }\n' > "$REPO/tests/unit/m.cpp"
    commit_all "quiet shapes"
    ratchets
    [ "$status" -eq 0 ]
}

# --- WidgetRef against the delete target -------------------------------------

@test "a WidgetRef compared with the target in a DELETE callback fails, in every spelling" {
    cat > "$REPO/include/o.h" <<'EOF'
class Base {
  protected:
    helix::ui::WidgetRef root_;
};
class Over : public Base {
    static void a(lv_event_t* e);
    static void b(lv_event_t* e);
    static void c(lv_event_t* e);
};
EOF
    cat > "$REPO/src/ui/o.cpp" <<'EOF'
static helix::ui::WidgetRef s_root;
void Over::a(lv_event_t* e) {
    if (self->root_ != lv_event_get_target_obj(e)) return;
}
void Over::b(lv_event_t* e) {
    auto* dying = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (dying == self->root_.get()) return;
}
void Over::c(lv_event_t* e) {
    if (lv_event_get_target(e) == root_) return;
}
void wire(lv_obj_t* o) {
    lv_obj_add_event_cb(o, Over::a, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(o, &Over::b, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(o, Over::c, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(
        o, [](lv_event_t* e) { if (s_root == lv_event_get_target_obj(e)) return; },
        LV_EVENT_DELETE, nullptr);
}
EOF
    commit_all "four compares"
    ratchets
    [ "$status" -eq 1 ]
    contains "src/ui/o.cpp:3: a WidgetRef compared" "$output"
    contains "src/ui/o.cpp:7: a WidgetRef compared" "$output"
    contains "src/ui/o.cpp:10: a WidgetRef compared" "$output"
    contains "src/ui/o.cpp:17: a WidgetRef compared" "$output"
}

@test "names_dying, a raw member, other events, other functions and comments all pass" {
    cat > "$REPO/include/q.h" <<'EOF'
class Holder {
    helix::ui::WidgetRef ref_;
    lv_obj_t* raw_ = nullptr;
    static void gone(lv_event_t* e);
    static void raw_gone(lv_event_t* e);
    static void clicked(lv_event_t* e);
    void elsewhere(lv_obj_t* o);
};
EOF
    cat > "$REPO/src/ui/q.cpp" <<'EOF'
void Holder::gone(lv_event_t* e) {
    // ref_ == lv_event_get_target_obj(e) is what this avoids
    if (self->ref_.names_dying(lv_event_get_target_obj(e))) self->ref_ = nullptr;
}
void Holder::raw_gone(lv_event_t* e) {
    if (self->raw_ != lv_event_get_target_obj(e)) return;
}
void Holder::clicked(lv_event_t* e) {
    if (self->ref_ == lv_event_get_target_obj(e)) return;
}
void Holder::elsewhere(lv_obj_t* o) {
    if (ref_ == o) return;
    lv_obj_add_event_cb(o, Holder::gone, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(o, Holder::raw_gone, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(o, Holder::clicked, LV_EVENT_CLICKED, nullptr);
}
EOF
    commit_all "quiet shapes"
    ratchets
    [ "$status" -eq 0 ]
}

# --- the qc wrapper -------------------------------------------------------------

qc_ratchets() {
    run bash -c '
        STAGED_ONLY=false; QC_TMP="$(mktemp -d)"; QC_COUNTS="$QC_TMP/counts"
        . "$1/scripts/qc/_lib.sh"
        . "$1/scripts/qc/growth_ratchets.sh"
        cd "$2" && mkdir -p scripts && ln -sf "$1/scripts/check_growth_ratchets.py" scripts/ \
            && ln -sf "$1/scripts/diff_base.py" scripts/
        qc_growth_ratchets' _ "$BATS_TEST_DIRNAME/../.." "$REPO"
}

@test "a blocking ratchet fails in the checker and the wrapper, and file size says nothing" {
    echo "int more;" >> "$REPO/src/big.cpp"
    inject "void Panel::refresh()" "get_printer_state().touch();"
    commit_all "grow and reach for the global"
    ratchets
    [ "$status" -eq 1 ]
    contains "❌ src/ui/panel.cpp: get_printer_state()" "$output"
    lacks "src/big.cpp" "$output"
    qc_ratchets
    [ "$status" -eq 1 ]
}

