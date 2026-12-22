#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Fixture tests of scripts/code_lint.sh, the tree-wide code lints. Each case
# pins one lint's behaviour on code it writes itself, or on a mutated copy of
# the file the lint guards: the shape it must catch and the idioms it must stay
# quiet about. The verdict over the real tree is quality-checks.sh's
# (qc_code_lint, qc_test_lint, qc_ui_lint), and each lint's reason lives beside
# it in the script.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    # shellcheck source=scripts/code_lint.sh
    . scripts/code_lint.sh
}

# A scratch tree holding the files a lint reads, so a lint_<name> function
# runs over it exactly as it runs over the repository. Leaves the test there.
fixture_root() {
    FIXTURE_ROOT="$BATS_TEST_TMPDIR/root"
    mkdir -p "$FIXTURE_ROOT"
    cd "$FIXTURE_ROOT" || return 1
}

# Writes stdin to $1 under the current directory, making its parent.
put() {
    mkdir -p "$(dirname "$1")"
    cat > "$1"
}

@test "the switch_printer cache-invalidation gate fails when the call is removed" {
    # Meta-test: a gate that cannot fail is not a gate. Strip the call from a
    # copy and confirm the check reports the #804 regression.
    local mutated="${BATS_TEST_TMPDIR}/application_no_clear.cpp"
    grep -v 'PrinterCacheRegistry::instance().invalidate_all()' src/application/printer_switch_flow.cpp > "$mutated"

    run check_switch_printer_clears_caches "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"#804"* ]]
}

@test "the switch_printer cache-invalidation gate fails when the call moves after teardown" {
    # The ordering half: invalidating after teardown re-reads the OLD printer's
    # values on the way down, so position matters as much as presence.
    local mutated="${BATS_TEST_TMPDIR}/application_late_clear.cpp"
    sed -e 's@^    PrinterCacheRegistry::instance().invalidate_all();@@' \
        -e 's@^    tear_down();@    tear_down();\n    PrinterCacheRegistry::instance().invalidate_all();@' \
        src/application/printer_switch_flow.cpp > "$mutated"

    run check_switch_printer_clears_caches "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"must precede"* ]]
}

@test "the switch_printer cache-invalidation gate fails when the function cannot be located" {
    # Fail-closed: a rename or signature change must break the gate loudly rather
    # than silently pass on an empty body.
    local mutated="${BATS_TEST_TMPDIR}/application_no_fn.cpp"
    sed -e 's@^bool PrinterSwitchFlow::switch_printer(@bool PrinterSwitchFlow::switch_printer_renamed(@' \
        src/application/printer_switch_flow.cpp > "$mutated"

    run check_switch_printer_clears_caches "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"could not locate"* ]]
}

@test "the switch_printer cache-invalidation gate fails when teardown is missing" {
    local mutated="${BATS_TEST_TMPDIR}/application_no_teardown.cpp"
    grep -v '^    tear_down();' src/application/printer_switch_flow.cpp > "$mutated"

    run check_switch_printer_clears_caches "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"does not call tear_down()"* ]]
}

@test "the RTTI gate catches each forbidden shape" {
    # Meta-test: a gate that cannot fail is not a gate.
    local f="${BATS_TEST_TMPDIR}/offender.cpp"
    cat > "$f" <<'EOF'
void a(Base* b) { auto* d = dynamic_cast<Derived*>(b); }
void b(const E& e) { log(typeid(e).name()); }
std::map<std::type_index, int> registry;
void c(const std::function<void()>& f) { f.target_type(); }
EOF
    run rtti_offenders "$(rtti_forbidden_pattern)" "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 4 ]
    contains "dynamic_cast" "$output"
    contains "typeid" "$output"
    contains "type_index" "$output"
    [[ "$output" == *"target_type"* ]]
}

@test "the RTTI gate stays quiet on prose and RTTI_OK opt-outs" {
    # The silent half matters as much as the loud half: every occurrence in the
    # tree today is a comment describing the RTTI-free replacement, and a gate
    # that fires on those gets switched off.
    local f="${BATS_TEST_TMPDIR}/quiet.cpp"
    cat > "$f" <<'EOF'
// Replaces typeid(e).name(), which needs RTTI - the firmware builds -fno-rtti.
/// Replacement for std::type_index map keys under -fno-rtti.
/**
 * stand-in for the `dynamic_cast<AmsBackendMock*>` it used to do - the
 * RTTI-free stand-in for `typeid(*this)`.
 */
void ok() { auto* p = plain_static_cast<T>(q); }
void hatch() { auto* d = dynamic_cast<Derived*>(b); } // RTTI_OK: desktop tool, never in the firmware slice
EOF
    run rtti_offenders "$(rtti_forbidden_pattern)" "$f"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the std::any gate catches type() comparisons but not ordinary type() getters" {
    local f="${BATS_TEST_TMPDIR}/any_shapes.cpp"
    cat > "$f" <<'EOF'
if (value.type() == typeid(bool)) {}
if (value.type() != typeid(float)) {}
log(value.type().name());
const bool portrait = is_portrait_layout(LayoutManager::instance().type());
switch (lm.type()) { default: break; }
if (const bool* held = std::any_cast<bool>(&value)) {}
EOF
    run rtti_offenders "$(rtti_any_pattern)" "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 3 ]
    lacks "LayoutManager" "$output"
    [[ "$output" != *"any_cast"* ]]
}

@test "the std::regex gate catches includes and uses, and stays quiet on prose and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/regex_shapes.cpp"
    cat > "$f" <<'SHAPES'
#include <regex>
static const std::regex re("a+");
std::smatch m;
auto it = std::sregex_iterator(s.begin(), s.end(), re);
// Plain string walking rather than std::regex, which overflows the stack.
auto hatch = std::regex("x"); // STD_REGEX_OK: test fixture
helix::Regex fine("a+");
SHAPES
    run code_offenders "$(std_regex_pattern)" STD_REGEX_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 4 ]
    lacks "Plain string" "$output"
    lacks "STD_REGEX_OK" "$output"
    lacks "helix::Regex" "$output"
}

@test "the move-order gate catches std::move(X) after a read through X and stays quiet on the split form and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/move_shapes.cpp"
    cat > "$f" <<'SHAPES'
ModalStack::instance().assume_ownership(modal->backdrop(), std::move(modal));
stack.adopt(m.backdrop(), std::move(m));
// stack.adopt(m.backdrop(), std::move(m));
stack.adopt(m->backdrop(), std::move(m)); // MOVE_ORDER_OK: test fixture
lv_obj_t* backdrop = modal->backdrop();
stack.adopt(backdrop, std::move(modal));
stack.adopt(other->backdrop(), std::move(modal));
stack.adopt(this_modal->backdrop(), std::move(modal));
SHAPES
    run move_arg_order_offenders "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 2 ]
    contains ":1:" "$output"
    contains ":2:" "$output"
}

@test "the event-sweep gate catches removal by index and stays quiet on named removal and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/sweep_shapes.cpp"
    cat > "$f" <<'SHAPES'
lv_obj_remove_event(back_button, i - 1);
if (ok) ::lv_obj_remove_event(obj, 0);
// Never lv_obj_remove_event(obj, 0): it takes the observer hooks too.
lv_obj_remove_event(obj, 1); // REMOVE_EVENT_OK: test fixture
lv_obj_remove_event_cb(obj, on_clicked);
lv_obj_remove_event_cb_with_user_data(obj, on_deleted, this);
my_lv_obj_remove_event(obj, 0);
SHAPES
    run code_offenders "$(remove_event_sweep_pattern)" REMOVE_EVENT_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 2 ]
    contains "back_button" "$output"
    contains "::lv_obj_remove_event" "$output"
    lacks "REMOVE_EVENT_OK" "$output"
    lacks "_cb" "$output"
    lacks "my_lv" "$output"
}

@test "the raw-thread gate catches spawns and stays quiet on members, ids and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/thread_shapes.cpp"
    cat > "$f" <<'SHAPES'
worker_ = std::thread([this] { run(); });
std::thread t(&Foo::run, this);
std::thread{fn}.detach();
auto fut = std::async(std::launch::async, fn);
std::jthread j([] {});
pthread_create(&tid, nullptr, run, this);
std::thread worker_;
std::jthread jworker_;
std::thread::id owner_;
std::vector<std::thread> pool_;
// Joined in the destructor: std::thread(...) must not outlive us.
auto hatch = std::async(std::launch::async, fn); // THREAD_OK: test fixture
worker_ = helix::make_thread([this] { run(); });
SHAPES
    run code_offenders "$(raw_thread_pattern)" THREAD_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 6 ]
    lacks "std::thread worker_;" "$output"
    lacks "jworker_" "$output"
    lacks "THREAD_OK" "$output"
    lacks "make_thread" "$output"
}

@test "the WiFiManager owner gate catches constructions and stays quiet on uses and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/wifi_owner_shapes.cpp"
    cat > "$f" <<'SHAPES'
auto wm = std::make_shared<WiFiManager>(true);
auto wm = std::make_unique<helix::WiFiManager>(std::move(b));
auto* wm = new WiFiManager(true);
WiFiManager wm(std::move(b));
helix::WiFiManager wm;
std::shared_ptr<WiFiManager> get_wifi_manager();
explicit WiFiManager(bool silent = false);
WiFiManager::~WiFiManager() {
friend class WiFiManagerTestAccess;
WiFiManager* manager = static_cast<WiFiManager*>(p);
// std::make_shared<WiFiManager>() in a comment
auto wm = std::make_shared<WiFiManager>(true); // WIFI_MANAGER_OWNER_OK: the one owner
SHAPES
    run code_offenders "$(wifi_manager_owner_pattern)" WIFI_MANAGER_OWNER_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 5 ]
    lacks "get_wifi_manager" "$output"
    lacks "explicit" "$output"
    lacks "TestAccess" "$output"
    lacks "static_cast" "$output"
    lacks "OWNER_OK" "$output"
}

@test "the subject-init gate catches bare declarations, and stays quiet on initialized, static and pointer forms" {
    local f="${BATS_TEST_TMPDIR}/subject_shapes.h"
    cat > "$f" <<'SHAPES'
    lv_subject_t bare_;
    lv_subject_t slots_[kMaxSlots];
    std::array<lv_subject_t, 4> rows_;
    lv_subject_t
        split_bare_; ///< clang-format moved the name
    mutable lv_subject_t mutable_bare_;
    ::lv_subject_t qualified_bare_;
    lv_subject_t first_bare_, second_bare_;
    lv_subject_t init_first_{}, trailing_bare_;
    lv_subject_t grid_[2][3];
    std::array<lv_subject_t, static_cast<size_t>(Kind::Count)> cast_rows_;
    lv_subject_t braced_{};
    lv_subject_t braced_slots_[kMaxSlots]{};
    std::array<lv_subject_t, 4> braced_rows_{};
    std::array<lv_subject_t, static_cast<size_t>(Kind::Count)> braced_cast_rows_{};
    lv_subject_t
        braced_split_{}; ///< clang-format moved the name
    mutable lv_subject_t braced_mutable_{};
    lv_subject_t braced_pair_a_{}, braced_pair_b_{};
    lv_subject_t braced_grid_[2][3]{};
    static lv_subject_t zeroed_by_storage;
    lv_subject_t* pointer_ = nullptr;
    extern lv_subject_t elsewhere;
    lv_subject_t hatch_; // SUBJECT_INIT_OK: test fixture
    // lv_subject_t in_a_comment_;
SHAPES
    run subject_offenders "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 10 ]
    contains "subject_shapes.h:4: " "$output"
    contains "split_bare_" "$output"
    lacks "braced" "$output"
    lacks "zeroed_by_storage" "$output"
    lacks "pointer_" "$output"
    lacks "elsewhere" "$output"
    lacks "SUBJECT_INIT_OK" "$output"
}

@test "the deferral gate catches raw idioms, and stays quiet on prose, cancel and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/defer_shapes.cpp"
    cat > "$f" <<'SHAPES'
lv_async_call(cb, this);
helix::ui::async_call([](void*) {}, nullptr);
helix::async::call_method(this, &T::m);
// lv_async_call(cb, this) in a comment
lv_async_call_cancel(cb, this);
simulate_ui_async_call([] {});
lv_async_call(cb, &slot); // LV_ASYNC_OK: test fixture
helix::ui::run_next_tick(tok, [] {});
SHAPES
    run code_offenders "$(defer_idiom_pattern)" LV_ASYNC_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 3 ]
    lacks "in a comment" "$output"
    lacks "_cancel" "$output"
    lacks "simulate_ui" "$output"
    lacks "LV_ASYNC_OK" "$output"
    lacks "run_next_tick" "$output"
}

@test "the queue_update tag gate catches tagless and wrapped calls, and skips tags and opt-outs" {
    local f="${BATS_TEST_TMPDIR}/queue_shapes.cpp"
    cat > "$f" <<'SHAPES'
helix::ui::queue_update([this]() {});
ui::queue_update(std::move(cb));
helix::ui::queue_update(
    [x]() {});
helix::ui::queue_update("Owner::method", [this]() {});
helix::ui::queue_update(
    "Owner::wrapped", [x]() {});
// helix::ui::queue_update([]() {}) in a comment
ui_queue_update([] {});
helix::ui::queue_update(tag, [o]() {}); // QUEUE_TAG_OK: forwarded literal
SHAPES
    CODE_LINT_JOIN="$(queue_split_pattern)" run code_offenders \
        "$(queue_untagged_pattern)" QUEUE_TAG_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 3 ]
    contains "queue_shapes.cpp:1: " "$output"
    contains "queue_shapes.cpp:3: " "$output"
    lacks "Owner::" "$output"
    lacks "in a comment" "$output"
    lacks "ui_queue_update" "$output"
    lacks "QUEUE_TAG_OK" "$output"
}

@test "the observer-name gate catches the retired spellings, and stays quiet on the new API and prose" {
    local f="${BATS_TEST_TMPDIR}/observer_shapes.cpp"
    cat > "$f" <<'SHAPES'
g = observe_int_sync<Panel>(s, this, h, lt);
g = helix::ui::observe_string<Panel>(s, this, h, lt);
g = observe_int_immediate<Panel>(s, this, h, lt);
g = observe_string_immediate(s, this, h, lt);
g = observe_int_async<Panel>(s, this, h, u, lt);
g = observe_print_state_immediate<Panel>(s, this, h, lt);
g = observe<int>(s, this, h, lt);
g = observe<const char*>(s, this, h, lt, Dispatch::Immediate);
g = observe_print_state<Panel>(s, this, h, lt);
// observe_int_sync<Panel>(s, this, h, lt) in a comment
auto observe_string_view = 3;
SHAPES
    run code_offenders "$(old_observer_pattern)" "" "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 6 ]
    lacks "in a comment" "$output"
    lacks "observe<int>" "$output"
    lacks "observe_print_state<Panel>" "$output"
    lacks "observe_string_view" "$output"
}

# --- Every extractable UI string is already in the translation catalogs ---
#
# `translation_sync.py sync` extracts from XML *and* C++, including the static
# tables that the UI translates through a variable (lv_tr(def.display_name) and
# friends -- see scripts/translations/cpp_tables.py). If a dry run would still
# add keys, someone shipped a user-facing string that no locale can translate.
# That is silent at runtime: lv_translation_get() falls back to the tag, so the
# string renders in English in all nine languages.
#
# The verdict over the tree is qc_translation_coverage in quality-checks.sh,
# which the pre-push hook, land-gate and the Code Quality workflow run. These
# cases pin that wiring.

# A missing .venv used to turn this gate into a warning in every mode. The full
# sweep is what pre-push and CI run, and a fresh clone (a cloud session, a new
# box) has no .venv until someone runs `make venv-setup`, so the last gate before
# main read as green over an untranslated lv_tr() key (prestonbrown/helixscreen#1507).
# Staged mode keeps the skip: pre-commit on a box without the venv must stay usable.

run_coverage_gate_without_venv() {
  # $1 = STAGED_ONLY value. Runs the real function body with the venv pointed
  # at a path that does not exist, and the timing helper stubbed out.
  bash -c '
    section_time() { :; }
    STAGED_ONLY="$1"
    VENV_PYTHON="/nonexistent/helix-venv/bin/python"
    . scripts/qc/translation_coverage.sh
    qc_translation_coverage
  ' _ "$1"
}

@test "the deinit_all logging gate fires when a log call is reintroduced" {
    local mutated="${BATS_TEST_TMPDIR}/subject_managed_panel_logs.h"
    sed -e 's@^        subjects_.clear();@        spdlog::trace("clearing");\n        subjects_.clear();@' \
        include/subject_managed_panel.h > "$mutated"

    run check_deinit_all_does_not_log "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"static destruction"* ]]
}

@test "the deinit_all logging gate reads the whole body, not a prefix" {
    # Extraction has to end on the brace that closes deinit_all(), not on the
    # first four-space "}" it meets. A nested block whose closing brace lands in
    # that column - a lambda, or a clang-format reflow - would otherwise end the
    # extraction early, and every line after it goes unchecked while the gate
    # reports green.
    local mutated="${BATS_TEST_TMPDIR}/subject_managed_panel_prefix.h"
    awk '
        /^        for \(size_t i = 0; i < subjects_.size\(\); \+\+i\) \{/ && !done {
            print "        if (subjects_.empty()) {"
            print "    }"
            print "        spdlog::trace(\"after the reflowed brace\");"
            done = 1
        }
        { print }
    ' include/subject_managed_panel.h > "$mutated"

    # The mutation has to actually be there, or this test passes vacuously.
    contains "after the reflowed brace" "$(cat "$mutated")"

    run check_deinit_all_does_not_log "$mutated"
    [ "$status" -eq 1 ]
    contains "static destruction" "$output"
}

@test "the deinit_all logging gate fails closed when the function is renamed" {
    local mutated="${BATS_TEST_TMPDIR}/subject_managed_panel_renamed.h"
    sed -e 's@^    void deinit_all() {@    void deinit_everything() {@' \
        include/subject_managed_panel.h > "$mutated"

    run check_deinit_all_does_not_log "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"could not locate"* ]]
}

# --- the vacuous-test ceiling has one home ---
# The nightly and mk/tests.mk both need the number. Written twice they drift,
# and the copy that drifts is the enforcing one, so the tree silently stops
# being held to the value it claims.

# --- the vacuous baseline can express a test name that starts with '#' ---
# Entries are keyed by exact test-case name, and names carry issue references.
# A parser that treats any leading '#' as a comment drops those entries in
# silence: the case reappears as a finding and the ratchet reads one too high.

@test "the ObserverGuard move gate fires when std::move comes back" {
    local mutated="${BATS_TEST_TMPDIR}/ui_observer_guard_moved.cpp"
    sed -e 's@std::exchange(other\.cleanup_, nullptr)@std::move(other.cleanup_)@' \
        src/core/observer_guard.cpp > "$mutated"

    run check_observer_guard_move_clears_cleanup "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"libc++"* ]]
}

@test "the ObserverGuard move gate fails closed when a move path disappears" {
    local mutated="${BATS_TEST_TMPDIR}/ui_observer_guard_dropped.cpp"
    awk '/cleanup_.*other\.cleanup_/ && !seen { seen = 1; next } { print }' \
        src/core/observer_guard.cpp > "$mutated"

    run check_observer_guard_move_clears_cleanup "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"expected exactly 2"* ]]
}

@test "the on_deactivate gate fires on a reintroduced override" {
    local dir="${BATS_TEST_TMPDIR}/reintroduced"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_thing.h" <<'EOF'
class ThingOverlay : public OverlayBase {
    void on_deactivate() override;
};
EOF

    run check_no_on_deactivate_overrides "$dir"
    [ "$status" -eq 1 ]
    [[ "$output" == *"on_deactivating(DeactivateReason)"* ]]
}

@test "the on_deactivate gate fires on an out-of-line definition" {
    local dir="${BATS_TEST_TMPDIR}/outofline"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_thing.cpp" <<'EOF'
void ThingOverlay::on_deactivate() {
    stop_scanning();
}
EOF

    run check_no_on_deactivate_overrides "$dir"
    [ "$status" -eq 1 ]
    [[ "$output" == *"ui_overlay_thing.cpp"* ]]
}

@test "the on_deactivate gate stays quiet on the hook, PanelWidget and prose" {
    local dir="${BATS_TEST_TMPDIR}/quiet"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_migrated.h" <<'EOF'
/// Fires when the overlay is popped; on_deactivate() reaches this via the base.
class MigratedOverlay : public OverlayBase {
  protected:
    void on_deactivating(DeactivateReason reason) override;
};
EOF
    cat > "$dir/clock_widget.h" <<'EOF'
class ClockWidget : public PanelWidget {
    void on_deactivate() override;
};
EOF
    cat > "$dir/panel_lifecycle.h" <<'EOF'
class ViewLifecycleBase : public IPanelLifecycle {
  public:
    void on_deactivate(DeactivateReason reason) final;
};
EOF

    run check_no_on_deactivate_overrides "$dir"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the cleanup gate fires on a log-only override" {
    local dir="${BATS_TEST_TMPDIR}/logonly"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_thing.h" <<'EOF'
class ThingOverlay : public OverlayBase {
  public:
    void cleanup() override;
};
EOF
    cat > "$dir/ui_overlay_thing.cpp" <<'EOF'
void ThingOverlay::cleanup() {
    spdlog::trace("[Thing] Cleanup");
}
EOF

    run check_overlay_cleanup_calls_base "$dir"
    [ "$status" -eq 1 ]
    [[ "$output" == *"ui_overlay_thing.cpp:1"* ]]
}

@test "the cleanup gate fires on an inline header override" {
    local dir="${BATS_TEST_TMPDIR}/inline"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_thing.h" <<'EOF'
class ThingOverlay : public OverlayBase {
  public:
    void cleanup() override {
        stop_polling();
    }
};
EOF

    run check_overlay_cleanup_calls_base "$dir"
    [ "$status" -eq 1 ]
    [[ "$output" == *"ui_overlay_thing.h:3"* ]]
}

@test "the cleanup gate reads each override separately, not the file as a whole" {
    # One correct override in a file does not vouch for a second one beside it.
    local dir="${BATS_TEST_TMPDIR}/twobodies"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_pair.h" <<'EOF'
class FirstOverlay : public OverlayBase {
    void cleanup() override;
};
class SecondOverlay : public OverlayBase {
    void cleanup() override;
};
EOF
    cat > "$dir/ui_overlay_pair.cpp" <<'EOF'
void FirstOverlay::cleanup() {
    stop_polling();
    OverlayBase::cleanup();
}

void SecondOverlay::cleanup() {
    stop_polling();
}
EOF

    run check_overlay_cleanup_calls_base "$dir"
    [ "$status" -eq 1 ]
    [[ "$output" == *"ui_overlay_pair.cpp:6"* ]]
}

@test "the cleanup gate stays quiet on a base call and on the other hierarchies" {
    local dir="${BATS_TEST_TMPDIR}/quietcleanup"
    mkdir -p "$dir"
    cat > "$dir/ui_overlay_good.h" <<'EOF'
class GoodOverlay : public OverlayBase {
  public:
    void cleanup() override;
};
EOF
    cat > "$dir/ui_overlay_good.cpp" <<'EOF'
void GoodOverlay::cleanup() {
    if (timer_) {
        lv_timer_cancel_safe(&timer_);
    }
    OverlayBase::cleanup();
}
EOF
    cat > "$dir/ui_wizard_step_thing.cpp" <<'EOF'
void WizardThingStep::cleanup() {
    spdlog::trace("[WizardThing] Cleanup");
}
EOF
    cat > "$dir/ui_thing_list_view.h" <<'EOF'
class ThingListView : public ContainerDeleteNet {
  public:
    void cleanup() {
        rows_.clear();
    }
};
EOF

    run check_overlay_cleanup_calls_base "$dir"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

# --- Hand-built tool labels and lane/slot offsets must route through display_numbering.h ---
# include/display_numbering.h keeps the storage-index -> display-number `+ 1`
# in exactly one function (helix::ui::lane_number()) and spells a gcode tool's
# label through exactly one function (helix::ui::tool_label()). Both are one
# line to rebuild by hand, which is exactly how they drift: one call site
# gets fixed and a sibling built the old way does not.
#
# scripts/check_tool_labels.sh is the gate. It runs as its own process here,
# the same way it runs from a shell prompt or CI, rather than sourcing its
# internals - SCAN_ROOT redirects it at a fixture directory instead of the
# real tree.

run_tool_label_gate() {
    SCAN_ROOT="$1" bash "$BATS_TEST_DIRNAME/../../scripts/check_tool_labels.sh"
}

@test "the tool label gate catches each forbidden shape" {
    # Meta-test: a gate that cannot fail is not a gate.
    local d="${BATS_TEST_TMPDIR}/offenders"
    mkdir -p "$d"
    cat > "$d/a.cpp" <<'EOF'
void a(char* b, int i) { snprintf(b, 8, "T%d", i); }
void c(char* b, int i) { snprintf(b, 8, "T{}", i); }
void e(int i) { auto s = "T" + std::to_string(i); }
void f(int slot_index) { auto s = fmt::format("Slot {}", slot_index + 1); }
void g(int backup) { auto s = fmt::format("Slot {} matches.", backup + 1); }
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 1 ]
    contains "T%d" "$output"
    contains "T{}" "$output"
    contains "std::to_string(i)" "$output"
    contains "slot_index + 1" "$output"
    contains "backup + 1" "$output"
}

@test "the tool label gate catches the spellings the tree actually uses" {
    # sizeof(buf) and lv_tr(...) each put a close paren between the formatting
    # call's open paren and the index; a pattern that bridges the gap with
    # [^)]* stops dead at that paren. These are the spellings of nearly every
    # real snprintf and fmt::format site, so a fixture without them certifies
    # nothing about the tree.
    local d="${BATS_TEST_TMPDIR}/real_spellings"
    mkdir -p "$d"
    cat > "$d/a.cpp" <<'EOF'
void h(char* buf, int slot_index) { snprintf(buf, sizeof(buf), "Slot %d", slot_index + 1); }
void i(int lane) { auto s = fmt::format(lv_tr("Lane {}"), lane + 1); }
void j(int gate) { lv_label_set_text_fmt(label, "Gate %d", gate + 1); }
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 1 ]
    contains "slot_index + 1" "$output"
    contains "lane + 1" "$output"
    contains "gate + 1" "$output"
}

@test "the tool label gate fails closed when the scan root is missing" {
    run run_tool_label_gate "${BATS_TEST_TMPDIR}/does_not_exist"
    [ "$status" -eq 1 ]
}

@test "the tool label gate catches an assignment that feeds a formatting call a few lines later" {
    # Shape 3: shape 2 only sees the arithmetic and the formatting call
    # together on one physical line. Splitting the assignment out reaches the
    # same display text and is the same violation.
    local d="${BATS_TEST_TMPDIR}/split_offenders"
    mkdir -p "$d"
    cat > "$d/a.cpp" <<'EOF'
void f(int slot_index) {
    int display_slot = slot_index + 1;
    std::string label = "unit";
    do_other_work();
    snprintf(tmp, sizeof(tmp), lv_tr("Current: Slot %d"), display_slot);
}
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 1 ]
    contains "int display_slot = slot_index + 1;" "$output"
    contains "display_slot);" "$output"
}

@test "the tool label gate stays quiet on a protocol field id with no formatting call" {
    # The silent half of shapes 2 and 3: the arithmetic alone is not the
    # violation, and neither is assigning it to a variable that a formatting
    # call never reads. Only building display text from it without
    # lane_number() is - matching the real allowlisted wire-format shape in
    # filament_slot_override_store.cpp, which is 1-based on the wire by spec.
    local d="${BATS_TEST_TMPDIR}/plain_offset"
    mkdir -p "$d"
    cat > "$d/quiet.cpp" <<'EOF'
void f(int slot_index) {
    wire_fields[slot_index + 1] = 0;
    unit_addrs.push_back(unit_index + 1);
}
void g(int slot_index) {
    int idx = slot_index + 1;
    registers_[idx] = 0;
}
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the tool label gate stays quiet on an spdlog diagnostic containing + 1" {
    local d="${BATS_TEST_TMPDIR}/spdlog_diag"
    mkdir -p "$d"
    cat > "$d/quiet.cpp" <<'EOF'
void f(int slot_index) {
    spdlog::debug("[Thing] resolved lane {}", slot_index + 1);
}
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the tool label gate stays quiet on filament_slot_override_store.cpp-style wire-format code" {
    # The whole file is allowlisted: format_lane_key builds BOTH forbidden
    # shapes on purpose - a 1-based "laneN" text key over a 0-based inner
    # field, per docs/specs/filament_slots.md.
    local d="${BATS_TEST_TMPDIR}/wire_format"
    mkdir -p "$d"
    cat > "$d/filament_slot_override_store.cpp" <<'EOF'
std::string format_lane_key(LaneKeyStyle style, int slot_index) {
    return style == LaneKeyStyle::Tool ? "T" + std::to_string(slot_index)
                                       : "lane" + std::to_string(slot_index + 1);
}
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the tool label gate stays quiet on a T<n> gcode emitter in ams_backend_*.cpp" {
    # ams_backend_*.cpp is allowlisted for shape 1 only: a T<n> built there is
    # gcode sent to firmware, not a label.
    local d="${BATS_TEST_TMPDIR}/gcode_emitter"
    mkdir -p "$d"
    cat > "$d/ams_backend_example.cpp" <<'EOF'
void select_tool(int tool_number) {
    execute_gcode("T" + std::to_string(tool_number));
}
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the tool label gate escape hatch suppresses a genuine one-off" {
    local d="${BATS_TEST_TMPDIR}/hatch"
    mkdir -p "$d"
    cat > "$d/hatch.cpp" <<'EOF'
void f(int i) { snprintf(b, 8, "T%d", i); } // DISPLAY_NUMBERING_OK: desktop-only debug scratch tool
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

getenv_pointer_live_across_setenv_files() {
    python3 scripts/check_source_rules.py --rule getenv-setenv "$@"
}

@test "the getenv/setenv gate fails on a missing scan root" {
    # A renamed root would otherwise scan nothing and pass vacuously.
    run getenv_pointer_live_across_setenv_files "${BATS_TEST_TMPDIR}/no-such-root"
    [ "$status" -ne 0 ]
    contains "does not exist" "$output"
}

@test "the getenv/setenv rule lists its own scan roots sorted by path" {
    # Without FILE arguments the rule walks the roots it names, and the sites
    # come out by path, not one suffix at a time.
    local root="${BATS_TEST_TMPDIR}/roots" d
    for d in tests src include tools firmware android server moonraker-plugin ui_xml; do
        mkdir -p "$root/$d"
        printf 'int base;\n' > "$root/$d/base.cpp"
    done
    printf 'void f() {\n    const char* p = getenv("A");\n    setenv("A", "b", 1);\n    use(p);\n}\n' > "$root/tests/b.cpp"
    printf 'void g() {\n    const char* q = getenv("A");\n    setenv("A", "b", 1);\n    use(q);\n}\n' > "$root/tests/a.h"
    run python3 scripts/check_source_rules.py --rule getenv-setenv --root "$root"
    [ "$status" -eq 1 ] || fail "two stale pointers passed: $output"
    [[ "$output" == *"tests/a.h:2:"*"tests/b.cpp:2:"* ]]
}

@test "the getenv/setenv gate fires on a pointer restored after a setenv" {
    # Meta-test: a gate that cannot fail is not a gate.
    local d="${BATS_TEST_TMPDIR}/stale"
    mkdir -p "$d"
    cat > "$d/restore.cpp" <<'EOF'
TEST_CASE("restores PATH through a stale pointer") {
    const char* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    run_thing();
    if (original) {
        setenv("PATH", original, 1);
    }
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -ne 0 ]
    contains "restore.cpp" "$output"
    contains "std::string" "$output"
}

@test "the getenv/setenv gate catches wrapped declarations and east-const" {
    # clang-format splits a long declaration across lines, and `char const*`
    # spells the same type; the capture regex has to see both.
    local d="${BATS_TEST_TMPDIR}/spelled"
    mkdir -p "$d"
    cat > "$d/wrapped.cpp" <<'EOF'
TEST_CASE("declaration wraps past the getenv") {
    const char* original_environment_path =
        std::getenv("PATH");
    setenv("PATH", "", 1);
    run_thing();
    setenv("PATH", original_environment_path, 1);
}
EOF
    cat > "$d/east_const.cpp" <<'EOF'
TEST_CASE("east const") {
    char const* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    run_thing();
    setenv("PATH", original, 1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -ne 0 ]
    contains "wrapped.cpp" "$output"
    contains "east_const.cpp" "$output"
}

@test "the getenv/setenv gate catches auto-spelled pointer captures" {
    # `auto*` and a bare `auto` initialized by the getenv() call itself
    # deduce the same raw pointer `char*` spells.
    local d="${BATS_TEST_TMPDIR}/autos"
    mkdir -p "$d"
    cat > "$d/auto_star.cpp" <<'EOF'
TEST_CASE("auto pointer spelling") {
    auto* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    run_thing();
    setenv("PATH", original, 1);
}
EOF
    cat > "$d/auto_value.cpp" <<'EOF'
TEST_CASE("auto by value is still a raw pointer") {
    auto mode = std::getenv("HELIX_MODE");
    setenv("HELIX_MODE", "1", 1);
    use(mode);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -ne 0 ]
    contains "auto_star.cpp" "$output"
    contains "auto_value.cpp" "$output"
}

@test "the getenv/setenv gate fires on a use later on the same line as the setenv" {
    # Only a read inside the setenv()'s own parentheses is an argument,
    # evaluated before the call runs; a read after the call completes is
    # post-setenv however close it sits.
    local d="${BATS_TEST_TMPDIR}/sameline"
    mkdir -p "$d"
    cat > "$d/same_line.cpp" <<'EOF'
TEST_CASE("a use hidden past an in-string url") {
    const char* base = std::getenv("HELIX_URL");
    setenv("HELIX_URL", "https://example.invalid/a//b", 1); if (base) { use(base); }
    do_work();
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -ne 0 ]
    contains "same_line.cpp" "$output"
}

@test "the getenv/setenv gate fires on a long same-function save/restore span" {
    # The window is a backstop, not the coverage edge: a save at the top of a
    # long Catch2 case and its restore at the bottom are one function and must
    # be caught however many lines sit between them.
    local d="${BATS_TEST_TMPDIR}/longspan"
    mkdir -p "$d"
    {
        echo 'TEST_CASE("long span") {'
        echo '    const char* original = std::getenv("PATH");'
        echo '    setenv("PATH", "", 1);'
        for _ in $(seq 70); do echo ''; done
        echo '    setenv("PATH", original, 1);'
        echo '}'
    } > "$d/long.cpp"
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -ne 0 ]
    contains "long.cpp" "$output"
}

@test "the getenv/setenv gate stays quiet on capture-time copies and immediate reads" {
    local d="${BATS_TEST_TMPDIR}/owned"
    mkdir -p "$d"
    cat > "$d/copied.cpp" <<'EOF'
TEST_CASE("copies the value out before the setenv") {
    std::string saved;
    if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
        saved = prev;
    }
    setenv("HELIX_CONFIG_DIR", "/tmp/x", 1);
    setenv("HELIX_CONFIG_DIR", saved.c_str(), 1);
}
EOF
    cat > "$d/immediate.cpp" <<'EOF'
TEST_CASE("reads and decides in one breath") {
    const char* existing = getenv("HELIX_CACHE_DIR");
    if (!existing || existing[0] == '\0')
        setenv("HELIX_CACHE_DIR", "/tmp/x", 1);
}
EOF
    cat > "$d/shared_guard.cpp" <<'EOF'
TEST_CASE("uses the shared guard") {
    helix::ScopedEnv env("PATH");
    setenv("PATH", "", 1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on a same-named local in a later function" {
    # The scope of a capture ends at the column-0 brace that closes its
    # function or class, so an unrelated `v` in the next function is a
    # different variable however near it sits.
    local d="${BATS_TEST_TMPDIR}/shadow"
    mkdir -p "$d"
    cat > "$d/shadow.cpp" <<'EOF'
void guard(const char* name) {
    const char* v = getenv(name);
    std::string saved = v;
    setenv(name, "", 1);
}

void unrelated_below() {
    for (auto v = table.begin(); v != table.end(); ++v) {
        use(*v);
    }
}
EOF
    cat > "$d/qualified.cpp" <<'EOF'
TEST_CASE("a member access on another object") {
    const char* original = std::getenv("PATH");
    std::string saved = original;
    setenv("PATH", "", 1);
    REQUIRE(cfg.original == 1);
    setenv("PATH", saved.c_str(), 1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on commented-out code and in-string slashes" {
    # Dead code inside /* */ cannot be a live bug, and a URL in a string
    # literal must not truncate the line's remaining text.
    local d="${BATS_TEST_TMPDIR}/deadcode"
    mkdir -p "$d"
    cat > "$d/commented.cpp" <<'EOF'
TEST_CASE("commented out") {
    setenv("X", "1", 1);
    /*
    const char* old = getenv("X");
    setenv("X", "", 1);
    setenv("X", old, 1);
    */
    do_work();
}
EOF
    cat > "$d/url.cpp" <<'EOF'
TEST_CASE("slashes inside a string literal") {
    const char* base = getenv("HELIX_URL");
    std::string saved = base;
    setenv("HELIX_URL", "https://example.invalid/a//b", 1);
    use(saved);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on string mentions and sibling methods" {
    # A name inside a log string is not a use, and a capture dies at its
    # closing brace, so one inline method's local never reaches the next
    # method's same-named local.
    local d="${BATS_TEST_TMPDIR}/quiet3"
    mkdir -p "$d"
    cat > "$d/log_string.cpp" <<'EOF'
TEST_CASE("mentions a name inside a log string") {
    const char* home = std::getenv("HOME");
    std::string saved = home;
    setenv("HOME", "/tmp/x", 1);
    log("could not expand $home in the config path");
    setenv("HOME", saved.c_str(), 1);
}
EOF
    cat > "$d/inline_methods.cpp" <<'EOF'
class Registry {
  public:
    const char* first_dir() {
        const char* dir = std::getenv("HELIX_FIRST_DIR");
        std::string saved = dir;
        setenv("HELIX_FIRST_DIR", "/tmp", 1);
        return saved.c_str();
    }
    void second() {
        for (auto dir = dirs.begin(); dir != dirs.end(); ++dir) {
            total += dir->size();
        }
    }
};
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on a re-assert and an auto copy" {
    # A read inside the setenv()'s parentheses is an argument, evaluated
    # before the call runs; an auto capture copied into owned storage
    # before any setenv is safe to keep using afterwards.
    local d="${BATS_TEST_TMPDIR}/quiet4"
    mkdir -p "$d"
    cat > "$d/reassert.cpp" <<'EOF'
TEST_CASE("re-asserts the current value") {
    const char* cur = std::getenv("HELIX_MODE");
    setenv("HELIX_MODE", cur, 1);
}
EOF
    cat > "$d/auto_copy.cpp" <<'EOF'
TEST_CASE("auto captured straight into owned storage") {
    auto existing = std::getenv("HELIX_CACHE_DIR");
    std::string saved = existing;
    setenv("HELIX_CACHE_DIR", "/tmp/x", 1);
    use(saved);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on a qualified ::name" {
    # A capture named `path` is not read by std::filesystem::path::iterator;
    # a variable can never appear as a scope qualifier on either side.
    local d="${BATS_TEST_TMPDIR}/quiet5"
    mkdir -p "$d"
    cat > "$d/qualified.cpp" <<'EOF'
TEST_CASE("iterates a filesystem path") {
    const char* path = std::getenv("HELIX_PATH");
    std::string saved = path;
    setenv("OTHER", "x", 1);
    std::filesystem::path::iterator it;
    for (auto seg = it; seg != end(); ++seg) {
        total += seg->string().size();
    }
    setenv("HELIX_PATH", saved.c_str(), 1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on a wrapped re-assert" {
    # The re-assert idiom split across lines by clang-format keeps the same
    # meaning: the read is still an argument of the call it belongs to.
    local d="${BATS_TEST_TMPDIR}/quiet6"
    mkdir -p "$d"
    cat > "$d/wrapped_reassert.cpp" <<'EOF'
TEST_CASE("re-asserts a long variable name") {
    const char* cur = std::getenv("HELIX_EXTENDED_CONFIGURATION_MODE");
    setenv("HELIX_EXTENDED_CONFIGURATION_MODE",
           cur,
           1);
}
EOF
    cat > "$d/wrapped_arg_use.cpp" <<'EOF'
TEST_CASE("restores with a wrapped call") {
    const char* original = std::getenv("PATH");
    std::string saved = original;
    setenv("PATH", "", 1);
    system("true");
    setenv("PATH",
           saved.c_str(),
           1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate stays quiet on a for-init capture's sibling" {
    # A capture declared in a for-init header is scoped to the statement:
    # its closing brace retires it, so a same-named local in a later loop
    # of the same function is never read against the dead capture.
    local d="${BATS_TEST_TMPDIR}/quiet7"
    mkdir -p "$d"
    cat > "$d/for_init.cpp" <<'EOF'
TEST_CASE("walks env then a table") {
    for (const char* p = std::getenv("HELIX_LIST"); *p; ++p) {
        count += (*p == ',');
    }
    setenv("OTHER", "x", 1);
    for (int i = 0; i < 3; ++i) {
        const char* p = table[i];
        use(p);
    }
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the getenv/setenv gate fires on a capture, setenv and use on one line" {
    local d="${BATS_TEST_TMPDIR}/fire5"
    mkdir -p "$d"
    cat > "$d/one_line_all.cpp" <<'EOF'
TEST_CASE("compresses the whole bug into one line") {
    const char* p = std::getenv("X"); setenv("X", "1", 1); use(p);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 1 ]
    contains "'p' from getenv() is read at line 2" "$output"
}

@test "the getenv/setenv gate fires on a read after an earlier same-line setenv" {
    # The first setenv completes before the second call's arguments are
    # evaluated, so passing the capture to the second is already a stale read.
    local d="${BATS_TEST_TMPDIR}/fire6"
    mkdir -p "$d"
    cat > "$d/two_setenv_one_line.cpp" <<'EOF'
TEST_CASE("sets two variables in one statement") {
    const char* p = std::getenv("B");
    setenv("A", "1", 1); setenv("B", p, 1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d"
    [ "$status" -eq 1 ]
    contains "'p' from getenv() is read at line 3" "$output"
}

@test "the override-store lifecycle gate fires on a hand-written construction" {
    # A gate that cannot fail is not a gate. Three spellings, all of which
    # persist nothing: the direct assignment, the split build-then-move, and a
    # differently-named member in a backend that never says override_store_.
    local d="${BATS_TEST_TMPDIR}/offender"
    mkdir -p "$d"
    cat > "$d/ams_backend_thing.cpp" <<'EOF'
void AmsBackendThing::on_started() {
    override_store_ = std::make_unique<helix::ams::FilamentSlotOverrideStore>(
        api_, "thing", helix::ams::lane_key_style_for(get_type()));
}
void AmsBackendThing::restart() {
    auto s = std::make_unique<helix::ams::FilamentSlotOverrideStore>(
        api_, "thing", helix::ams::lane_key_style_for(get_type()));
    override_store_ = std::move(s);
}
void AmsBackendThing::third() {
    slot_store_.reset(new helix::ams::FilamentSlotOverrideStore(api_, "thing", style));
}
EOF
    run override_store_offenders "$d"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 3 ]
    contains "FilamentSlotOverrideStore" "$output"
}

@test "the override-store gate stays quiet on the two sanctioned openers" {
    # The silent half: the backends' one opener and AmsState's bypass store,
    # each in its own file, each as the one assignment the gate allows.
    local d="${BATS_TEST_TMPDIR}/quiet/printer"
    mkdir -p "$d"
    cat > "$d/ams_subscription_backend.cpp" <<'EOF'
void AmsSubscriptionBackend::open_lane_record_store(std::string id, std::string ns) {
    std::lock_guard<std::mutex> lock(mutex_);
        override_store_ = std::make_unique<helix::ams::FilamentSlotOverrideStore>(
            api_, std::move(id), helix::ams::lane_key_style_for(get_type()), std::move(ns));
}
EOF
    cat > "$d/ams_state_external_spool.cpp" <<'EOF'
void AmsState::open_bypass_store() {
    bypass_store_ = std::make_unique<helix::ams::FilamentSlotOverrideStore>(api, "bypass", style);
}
EOF
    run override_store_offenders "$d"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "the slot-validator gate fires on a backend-local copy" {
    local d="${BATS_TEST_TMPDIR}/offender"
    mkdir -p "$d"
    cat > "$d/ams_backend_thing.h" <<'EOF'
class AmsBackendThing : public AmsSubscriptionBackend {
    AmsError validate_slot_index(int slot_index) const;
};
EOF
    run slot_validator_offenders "$d"
    [ "$status" -eq 0 ]
    contains "validate_slot_index" "$output"
}

@test "the own-endpoint gate fires on a plain requests:: call" {
    local d="${BATS_TEST_TMPDIR}/offender/src/diagnostics"
    mkdir -p "$d" "$d/../update"
    printf '    // requests::request is fine in a comment\n' > "$d/../update/update_checker.cpp"
    printf '    auto r = requests::request(req);\n' > "$d/telemetry_manager.cpp"
    printf '    hv::HttpClient cli;\n' > "$d/crash_reporter.cpp"
    printf '    req->headers["X-API-Key"] = kApiKey;\n' > "$d/ingest_client.cpp"
    mkdir -p "$d/../ui"
    printf 'auto u = "https://api.github.com/x";\nauto r = requests::get(u);\n' > "$d/../ui/rogue.cpp"
    printf 'auto u = "https://helixscreen.org/x";\nauto r = helix::tls::trusted_request(q);\n' \
        > "$d/../ui/fine.cpp"
    printf 'auto u = "https://helixscreen.org/docs";\n' > "$d/../ui/link_only.cpp"
    printf '    req->headers["X-API-Key"] = key;\n' > "$d/../ui/keyed.cpp"
    printf 'int f() {\n    auto r = requests::request(req);\n}\nvoid up() {\n    const std::string url = worker_url();\n    auto r = requests::request(req);\n}\n' \
        > "$d/debug_bundle_collector.cpp"
    run own_endpoint_http_offenders "${BATS_TEST_TMPDIR}/offender"
    [ "$status" -eq 0 ]
    contains "telemetry_manager.cpp" "$output"
    contains "debug_bundle_collector.cpp:6" "$output"
    contains "crash_reporter.cpp" "$output"
    contains "src/ui/rogue.cpp" "$output"
    lacks "fine.cpp" "$output"
    lacks "link_only.cpp" "$output"
    lacks "update_checker.cpp" "$output"
    lacks "debug_bundle_collector.cpp:2" "$output"
    contains "keyed.cpp" "$output"
    lacks "ingest_client.cpp" "$output"
}

# --- Vendor branches in generic code ---
# A vendor name belongs to one module per capability (.claude/rules/vendor-abstraction.md).
# The ratchet lets counts fall and never rise. qc_vendor_branches in
# quality-checks.sh runs it over the tree; these cases pin the script.

init_list_ternary_offenders() {
    python3 scripts/check_source_rules.py --rule init-list-ternary "$@"
}

@test "the initializer_list ternary gate flags stored, braced and member picks and stays quiet on a call argument" {
    local f="${BATS_TEST_TMPDIR}/init_list_shapes.cpp"
    cat > "$f" <<'SHAPES'
void stored(bool c) {
    const auto keys = c ? std::initializer_list<const char*>{"a", "b"}
                        : std::initializer_list<const char*>{"a"};
}
std::initializer_list<int> returned(bool c) {
    return c ? std::initializer_list<int>{1} : std::initializer_list<int>{2};
}
void argument(bool c) {
    check_opts(L, 1,
               c ? std::initializer_list<const char*>{"fill", "radius"}
                 : std::initializer_list<const char*>{"fill"});
    const bool ok = known(c ? std::initializer_list<int>{1} : std::initializer_list<int>{2});
    c ? std::initializer_list<int>{1} : std::initializer_list<int>{2};
}
void braced(bool c) {
    std::initializer_list<int> k{c ? std::initializer_list<int>{1} : std::initializer_list<int>{2}};
}
struct Keys {
    Keys(bool c) : n_(0), keys_(c ? std::initializer_list<int>{1} : std::initializer_list<int>{2}) {}
    Keys(int c) : keys_{c ? std::initializer_list<int>{1} : std::initializer_list<int>{2}} {}
    std::initializer_list<int> keys_;
    int n_;
};
void braced_argument(bool c) {
    use({c ? std::initializer_list<int>{1} : std::initializer_list<int>{2}});
    if (known(c ? std::initializer_list<int>{1} : std::initializer_list<int>{2})) {}
}
void copied(bool c) {
    std::vector<int> v = c ? std::initializer_list<int>{1} : std::initializer_list<int>{2};
    std::vector<int> w{c ? std::initializer_list<int>{1} : std::initializer_list<int>{2}};
}
void hatch(bool c) {
    // INIT_LIST_TERNARY_OK: test fixture
    auto k = c ? std::initializer_list<int>{1} : std::initializer_list<int>{2};
}
// Prose: c ? std::initializer_list<int>{1} : std::initializer_list<int>{2} = bad
std::initializer_list<int> plain = {1, 2};
SHAPES
    run init_list_ternary_offenders "$f"
    [ "$status" -eq 1 ]
    [ "${#lines[@]}" -eq 5 ]
    contains "init_list_shapes.cpp:2:" "$output"
    contains "init_list_shapes.cpp:6:" "$output"
    contains "init_list_shapes.cpp:16:" "$output"
    contains "init_list_shapes.cpp:19:" "$output"
    contains "init_list_shapes.cpp:20:" "$output"
    lacks "check_opts" "$output"
    lacks ":10:" "$output"
    lacks ":12:" "$output"
    lacks ":13:" "$output"
    lacks ":25:" "$output"
    lacks ":26:" "$output"
    lacks ":29:" "$output"
    lacks ":30:" "$output"
    lacks ":34:" "$output"
}

@test "the initializer_list ternary gate flags the AFC lane-name keys as they were before the fix" {
    local f="${BATS_TEST_TMPDIR}/afc_status_parse.cpp"
    cp "$BATS_TEST_DIRNAME/fixtures/afc_status_parse_pre_40318bf81d.cpp.txt" "$f"
    run init_list_ternary_offenders "$f"
    [ "$status" -eq 1 ]
    contains "afc_status_parse.cpp:" "$output"
    contains "std::initializer_list<const char*>{\"name\", \"filament_name\"}" "$output"
}

@test "the address-key gate catches constant keys, and stays quiet on writable keys and char values" {
    local f="${BATS_TEST_TMPDIR}/key_shapes.cpp"
    cat > "$f" <<'SHAPES'
const char kStateKey = 0;
static const char kStaticKey = 0;
constexpr char kConstexprKey{};
const unsigned char kByteKey = 0;
const RegistryKey kConstRegistry;
static const helix::plugin::RegistryKey kQualified;
RegistryKey const kEastConst;
RegistryKey g_state_key{"state"};
static RegistryKey g_static_key{"static"};
char g_plain_key;
constexpr char kSeparator = '/';
const char* kName = "x";
const char kHatch = 0; // ADDRESS_KEY_OK: test fixture
// const char kInComment = 0;
SHAPES
    run code_offenders "$(address_key_pattern)" ADDRESS_KEY_OK "$f"
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 7 ]
    contains "key_shapes.cpp:1: " "$output"
    contains "kEastConst" "$output"
    lacks "g_state_key" "$output"
    lacks "g_static_key" "$output"
    lacks "g_plain_key" "$output"
    lacks "kSeparator" "$output"
    lacks "kName" "$output"
    lacks "ADDRESS_KEY_OK" "$output"
    lacks "kInComment" "$output"
}

@test "the raw set_temperature lint fires on direct sends and stays quiet on the controller" {
    local f="$BATS_TEST_TMPDIR/temps.cpp"
    cat > "$f" <<'EOF'
api_->set_temperature("extruder", 200, ok, err);
client->set_temperature(heater, 60);
controller->set_temperature(heater, 60);
EOF
    run raw_set_temperature_offenders "$f"
    contains "api_->set_temperature" "$output"
    contains "client->set_temperature" "$output"
    lacks "controller" "$output"
}

@test "the centidegree lint fires on tracked code and skips the changelog" {
    fixture_root
    git init -q .
    printf 'int centidegrees = 0;\n' | put src/temps.cpp
    printf 'Renamed centidegrees.\n' | put CHANGELOG.md
    git add src/temps.cpp CHANGELOG.md
    run lint_centidegree_misnomer
    [ "$status" -eq 1 ]
    contains "src/temps.cpp" "$output"
    lacks "CHANGELOG" "$output"
    printf 'int decidegrees = 0;\n' > src/temps.cpp
    git add src/temps.cpp
    run lint_centidegree_misnomer
    [ "$status" -eq 0 ]
}

@test "the inline decidegree lint catches x10 and x100 conversions and stays quiet on helpers" {
    local f="$BATS_TEST_TMPDIR/conv.cpp"
    cat > "$f" <<'EOF'
int deg = target / 10;
int deci = nozzle_temp * 10;
int shown = chamber_deci / 100;
int d = helix::units::deci_to_degrees(target);
int mm = value / 100;
int z = bed_mesh_z * 100;
// keypad value * 10 explains the scale
int pid = heater_count * 105;
EOF
    run inline_decidegree_offenders "$f"
    [ "${#lines[@]}" -eq 3 ]
    lacks "deci_to_degrees" "$output"
    lacks "value / 100" "$output"
    lacks "bed_mesh_z" "$output"
}

@test "the bare fmt lint catches a standalone fmt include and stays quiet on spdlog's" {
    local f="$BATS_TEST_TMPDIR/fmt.cpp"
    cat > "$f" <<'EOF'
#include <fmt/format.h>
#  include <fmt/ranges.h>
#include <spdlog/fmt/fmt.h>
// #include <fmt/core.h> in prose
#include <fmt/chrono.h> // FMT_INCLUDE_OK: test fixture
EOF
    run code_offenders "$(bare_fmt_include_pattern)" FMT_INCLUDE_OK "$f"
    [ "${#lines[@]}" -eq 2 ]
    lacks "spdlog" "$output"
    lacks "FMT_INCLUDE_OK" "$output"
}

@test "the json.hpp header lint catches the full library and stays quiet on json_fwd.h and opt-outs" {
    local f="$BATS_TEST_TMPDIR/json.h"
    cat > "$f" <<'EOF'
#include "hv/json.hpp"
#  include <hv/json.hpp>
#include "json_fwd.h"
// #include "hv/json.hpp" in prose
#include "hv/json.hpp" // JSON_HPP_OK: test fixture
EOF
    run code_offenders "$(json_hpp_include_pattern)" JSON_HPP_OK "$f"
    [ "${#lines[@]}" -eq 2 ]
    lacks "json_fwd" "$output"
    lacks "JSON_HPP_OK" "$output"
}

@test "the ESP32 heap-walk lint fires on a walk in a per-event path and skips comments" {
    local f
    fixture_root
    for f in $ESP32_PER_EVENT_FILES; do printf 'int x = 0;\n' | put "$f"; done
    printf '// heap_caps_get_largest_free_block walks the heap\nsize_t n = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);\n' |
        put include/tinfl_inflate.h
    run lint_esp32_psram_walk
    [ "$status" -eq 0 ]
    printf 'size_t b = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);\n' | put src/ui/print/ui_panel_print_status.cpp
    run lint_esp32_psram_walk
    [ "$status" -eq 1 ]
    contains "ui_panel_print_status.cpp" "$output"
    printf 'int x = 0;\n' | put src/ui/print/ui_panel_print_status.cpp
    printf 'size_t n = 0;\n' | put include/tinfl_inflate.h
    run lint_esp32_psram_walk
    [ "$status" -eq 1 ]
    contains "no longer reads free PSRAM" "$output"
}

@test "the guided-flow lint fires on a family the builtin list or a boot path skips" {
    fixture_root
    printf 'void register_wifi_device_flows();\nvoid register_led_device_flows();\nvoid register_builtin_guided_device_flows();\n' |
        put include/ui_guided_device_flow.h
    printf 'void (*const kFlows[])() = {\n    register_wifi_device_flows,\n    register_led_device_flows,\n};\n' |
        put src/ui/filament/ui_guided_device_flow.cpp
    printf '    register_builtin_guided_device_flows();\n' | put src/application/application_startup.cpp
    printf '    register_builtin_guided_device_flows();\n' | put firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    run lint_guided_device_flows
    [ "$status" -eq 0 ] || fail "$output"
    printf 'void (*const kFlows[])() = {\n    register_wifi_device_flows,\n};\n' |
        put src/ui/filament/ui_guided_device_flow.cpp
    printf 'void boot() {}\n' | put firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    run lint_guided_device_flows
    [ "$status" -eq 1 ]
    contains "register_led_device_flows" "$output"
    contains "app_boot.cpp does not call" "$output"
}

@test "the custom-widget lint fires on a boot path that skips the shared list or registers its own" {
    local boot=firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    fixture_root
    printf '    helix::register_custom_widgets();\n' | put src/application/application_startup.cpp
    printf '    helix::register_custom_widgets();\n' | put "$boot"
    run lint_custom_widgets_shared
    [ "$status" -eq 0 ] || fail "$output"
    printf '    helix::register_custom_widgets();\n    helix::ui::register_plate_glow_widget();\n' |
        put src/application/application_startup.cpp
    run lint_custom_widgets_shared
    [ "$status" -eq 1 ]
    contains "application_startup.cpp:2:" "$output"
    printf '    helix::register_custom_widgets();\n' | put src/application/application_startup.cpp
    printf '    ui_card_register();\n' | put "$boot"
    run lint_custom_widgets_shared
    [ "$status" -eq 1 ]
    contains "app_boot.cpp does not call register_custom_widgets() once" "$output"
    contains "app_boot.cpp:1:" "$output"
}

# Lays out tests/ under $BATS_TEST_TMPDIR/mockclients with the real helper's
# path, cds there, and writes $1 as tests/unit/client.cpp.
mock_client_tree() {
    local d="$BATS_TEST_TMPDIR/mockclients"
    mkdir -p "$d/tests/test_helpers" "$d/tests/unit"
    printf 'class MockClientSubclass : public MoonrakerClientMock {\n};\n' \
        > "$d/tests/test_helpers/mock_client_subclass.h"
    printf '%s\n' "$1" > "$d/tests/unit/client.cpp"
    cd "$d"
}

@test "the chamber-target lint fires on the raw subject and stays quiet on the effective one" {
    fixture_root
    printf '<temp_display bind_target="chamber_effective_target" bind_mode="chamber_mode"/>\n' | put ui_xml/chamber.xml
    run lint_chamber_target_binding
    [ "$status" -eq 0 ]
    printf '<temp_display bind_target="chamber_target"/>\n' | put ui_xml/components/raw.xml
    run lint_chamber_target_binding
    [ "$status" -eq 1 ]
    contains "raw.xml" "$output"
}

# --- The driver and its wiring into quality-checks.sh ---

@test "the stripped-assets lint fires on a consumer of a stripped image and on losing the registered one" {
    fixture_root
    : | put mk/cross.mk
    : | put assets/images/printer_400.png
    echo 'const char* kImg = "A:assets/images/printer_400.png";' | put src/ui/printer_image.cpp
    mkdir -p include ui_xml assets/config tests/unit
    run lint_stripped_assets_unreferenced
    [ "$status" -eq 0 ] || fail "$output"

    echo '<img src="orcaslicer test cube.PNG"/>' | put ui_xml/cube.xml
    echo 'auto p = "assets/images/printer.png";' | put tests/unit/test_thumb.cpp
    echo '	rm -f $(STAGE)/assets/images/printer_400.png' | put mk/cross.mk
    run lint_stripped_assets_unreferenced
    [ "$status" -eq 1 ]
    contains "ui_xml/cube.xml" "$output"
    contains "tests/unit/test_thumb.cpp" "$output"
    contains "mk/cross.mk deletes printer_400.png" "$output"
}

@test "the driver names each failing lint and fails, and refuses an unknown lint or group" {
    lint_fake_pass() { :; }
    lint_fake_fail() { echo "offender.cpp:3: bad"; return 1; }
    run code_lint_run fake_pass fake_fail
    [ "$status" -eq 1 ]
    contains "FAIL fake_fail" "$output"
    contains "    offender.cpp:3: bad" "$output"
    lacks "FAIL fake_pass" "$output"
    contains "2 lint(s), 1 failed" "$output"
    run code_lint_run fake_pass
    [ "$status" -eq 0 ]
    run scripts/code_lint.sh no_such_lint
    [ "$status" -eq 2 ]
    run scripts/code_lint.sh --group no_such_group
    [ "$status" -eq 2 ]
}

@test "a lint with no files, or a listed file that is gone, reports instead of passing" {
    run code_offenders "anything" ""
    contains "no files to scan" "$output"
    run code_offenders "anything" "" /dev/null
    contains "no files to scan" "$output"
    run code_offenders "anything" "" src/no_such_file_anywhere.cpp
    contains "no_such_file_anywhere.cpp is gone" "$output"
}
