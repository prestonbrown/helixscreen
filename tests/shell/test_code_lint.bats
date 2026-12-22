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
    local mutated="${BATS_TEST_TMPDIR}/application_no_clear.cpp"
    grep -v 'PrinterCacheRegistry::instance().invalidate_all()' src/application/printer_switch_flow.cpp > "$mutated"

    run check_switch_printer_clears_caches "$mutated"
    [ "$status" -eq 1 ]
    [[ "$output" == *"#804"* ]]
}

# Each row is a lint, a line it must report and, where it has a near miss, a line
# it must not.
PATTERN_ROWS=(
    'rtti|auto* d = dynamic_cast<Derived*>(b);|// Replaces typeid(e).name(), which needs RTTI.'
    'rtti|log(typeid(e).name());|dynamic_cast<D*>(b); // RTTI_OK: desktop tool'
    'rtti|std::map<std::type_index, int> registry;|'
    'rtti|f.target_type();|'
    'any|if (value.type() != typeid(float)) {}|switch (lm.type()) { default: break; }'
    'any|log(value.type().name());|if (auto* held = std::any_cast<bool>(&value)) {}'
    'regex|#include <regex>|helix::Regex fine("a+");'
    'regex|auto it = std::sregex_iterator(a, b, re);|// Plain walking rather than std::regex.'
    'move|stack.adopt(m.backdrop(), std::move(m));|stack.adopt(other->backdrop(), std::move(modal));'
    'sweep|if (ok) ::lv_obj_remove_event(obj, 0);|lv_obj_remove_event_cb(obj, on_clicked);'
    'thread|worker_ = std::thread([this] { run(); });|std::thread::id owner_;'
    'thread|auto fut = std::async(std::launch::async, fn);|std::vector<std::thread> pool_;'
    'thread|std::jthread j([] {});|std::jthread jworker_;'
    'thread|pthread_create(&tid, nullptr, run, this);|worker_ = helix::make_thread(fn);'
    'wifi|auto wm = std::make_unique<helix::WiFiManager>(std::move(b));|std::shared_ptr<WiFiManager> get_wifi_manager();'
    'wifi|auto* wm = new WiFiManager(true);|explicit WiFiManager(bool silent = false);'
    'wifi|WiFiManager wm(std::move(b));|friend class WiFiManagerTestAccess;'
    'subject|    lv_subject_t bare_;|    lv_subject_t braced_slots_[kMaxSlots]{};'
    'subject|    std::array<lv_subject_t, 4> rows_;|    static lv_subject_t zeroed_by_storage;'
    'subject|    lv_subject_t\n        split_bare_;|    lv_subject_t\n        braced_split_{};'
    'subject|    lv_subject_t init_first_{}, trailing_bare_;|    lv_subject_t* pointer_ = nullptr;'
    'defer|lv_async_call(cb, this);|lv_async_call_cancel(cb, this);'
    'defer|helix::ui::async_call(cb, nullptr);|simulate_ui_async_call([] {});'
    'defer|helix::async::call_method(this, &T::m);|helix::ui::run_next_tick(tok, [] {});'
    'queue|helix::ui::queue_update([this]() {});|helix::ui::queue_update("Owner::method", [this]() {});'
    'queue|helix::ui::queue_update(\n    [x]() {});|helix::ui::queue_update(\n    "Owner::wrapped", [x]() {});'
    'queue|ui::queue_update(std::move(cb));|ui_queue_update([] {});'
    'observer|g = observe_int_sync<Panel>(s, this, h, lt);|g = observe<int>(s, this, h, lt);'
    'observer|g = observe_print_state_immediate<Panel>(s, this, h, lt);|g = observe_print_state<Panel>(s, this, h, lt);'
    'store|override_store_ = std::make_unique<helix::ams::FilamentSlotOverrideStore>(api_);|'
    'store|auto s = std::make_unique<helix::ams::FilamentSlotOverrideStore>(api_);|'
    'store|slot_store_.reset(new helix::ams::FilamentSlotOverrideStore(api_));|'
    'validator|    AmsError validate_slot_index(int slot_index) const;|    return validate_slot_index(i);'
    'address|static const char kStaticKey = 0;|constexpr char kSeparator = '"'"'/'"'"';'
    'address|RegistryKey const kEastConst;|RegistryKey g_state_key{"state"};'
    'set_temp|api_->set_temperature("extruder", 200, ok, err);|controller->set_temperature(heater, 60);'
    'set_temp|client->set_temperature(heater, 60);|'
    'decidegree|int deg = target / 10;|int d = helix::units::deci_to_degrees(target);'
    'decidegree|int shown = chamber_deci / 100;|int mm = value / 100;'
    'fmt|#  include <fmt/ranges.h>|#include <spdlog/fmt/fmt.h>'
    'json|#include "hv/json.hpp"|#include "json_fwd.h"'
    'centidegree|int centidegrees = 0;|Renamed centidegrees.'
    'chamber|<temp_display bind_target="chamber_target"/>|<temp_display bind_target="chamber_effective_target"/>'
)

# Writes $2 to the file lint $1 reads, under the current directory, and runs it.
# $3 is "bad" or "good": the lints that exempt files by name get the exempt one.
pattern_lint() {
    local lint=$1 f=probe.cpp
    case "$lint-$3" in
        store-good) f=printer/ams_subscription_backend.cpp ;;
        validator-*) f=ams_backend_probe.h ;;
        subject-*) f=probe.h ;;
        centidegree-bad) f=src/temps.cpp ;;
        centidegree-good) f=CHANGELOG.md ;;
        chamber-*) f=ui_xml/probe.xml ;;
    esac
    printf '%b\n' "$2" | put "$f"
    case $lint in
        rtti) rtti_offenders "$(rtti_forbidden_pattern)" $f ;;
        any) rtti_offenders "$(rtti_any_pattern)" $f ;;
        regex) code_offenders "$(std_regex_pattern)" STD_REGEX_OK $f ;;
        move) move_arg_order_offenders $f ;;
        sweep) code_offenders "$(remove_event_sweep_pattern)" REMOVE_EVENT_OK $f ;;
        thread) code_offenders "$(raw_thread_pattern)" THREAD_OK $f ;;
        wifi) code_offenders "$(wifi_manager_owner_pattern)" WIFI_MANAGER_OWNER_OK $f ;;
        subject) subject_offenders $f ;;
        defer) code_offenders "$(defer_idiom_pattern)" LV_ASYNC_OK $f ;;
        queue) CODE_LINT_JOIN="$(queue_split_pattern)" code_offenders "$(queue_untagged_pattern)" QUEUE_TAG_OK $f ;;
        observer) code_offenders "$(old_observer_pattern)" "" $f ;;
        store) override_store_offenders . ;;
        validator) slot_validator_offenders . ;;
        address) code_offenders "$(address_key_pattern)" ADDRESS_KEY_OK $f ;;
        set_temp) raw_set_temperature_offenders $f ;;
        decidegree) inline_decidegree_offenders $f ;;
        fmt) code_offenders "$(bare_fmt_include_pattern)" FMT_INCLUDE_OK $f ;;
        json) code_offenders "$(json_hpp_include_pattern)" JSON_HPP_OK $f ;;
        centidegree) git init -q . && git add $f && lint_centidegree_misnomer ;;
        chamber) lint_chamber_target_binding ;;
    esac
}

@test "each pattern lint reports the offending line and passes its near miss" {
    local row lint bad good n=0
    for row in "${PATTERN_ROWS[@]}"; do
        IFS='|' read -r lint bad good <<<"$row"
        n=$((n + 1))
        mkdir -p "$BATS_TEST_TMPDIR/$n/bad" "$BATS_TEST_TMPDIR/$n/good"
        # A hit names line 1; lint_centidegree_misnomer names the file only.
        run eval 'cd "$BATS_TEST_TMPDIR/$n/bad" && pattern_lint "$lint" "$bad" bad'
        grep -qE '(^|:)1:|src/temps\.cpp' <<<"$output" || { echo "row: $row: not reported: $output"; return 1; }
        [ -n "$good" ] || continue
        run eval 'cd "$BATS_TEST_TMPDIR/$n/good" && pattern_lint "$lint" "$good" good'
        [ -z "$output" ] || { echo "row: $row: near miss reported: $output"; return 1; }
    done
}

# deinit_all() runs during static destruction, so a log call there crashes at
# exit; the call planted here sits past a nested block whose brace lands in the
# function's own column. A std::move from ObserverGuard's cleanup_ keeps the
# source's target on libc++.
@test "the deinit_all logging and ObserverGuard move gates fire on a planted break" {
    local mutated="${BATS_TEST_TMPDIR}/subject_managed_panel.h"
    awk '
        /^        for \(size_t i = 0; i < subjects_.size\(\); \+\+i\) \{/ && !done {
            print "        if (subjects_.empty()) {"
            print "    }"
            print "        spdlog::trace(\"after the reflowed brace\");"
            done = 1
        }
        { print }
    ' include/subject_managed_panel.h > "$mutated"
    contains "after the reflowed brace" "$(cat "$mutated")"
    run check_deinit_all_does_not_log "$mutated"
    [ "$status" -eq 1 ]
    contains "static destruction" "$output"

    mutated="${BATS_TEST_TMPDIR}/observer_guard.cpp"
    sed -e 's@std::exchange(other\.cleanup_, nullptr)@std::move(other.cleanup_)@' \
        src/core/observer_guard.cpp > "$mutated"
    run check_observer_guard_move_clears_cleanup "$mutated"
    [ "$status" -eq 1 ]
    contains "libc++" "$output"
}

# A popped overlay is torn down through on_deactivating() and cleanup(). The
# other hierarchies keep an on_deactivate() and a cleanup() of their own.
@test "the overlay teardown gates report the old hook and a cleanup that skips the base" {
    fixture_root
    put src/ui_overlay_bad.h <<'EOF'
class BadOverlay : public OverlayBase {
    void on_deactivate() override;
    void cleanup() override {
        stop_polling();
    }
};
EOF
    put src/ui_overlay_pair.h <<'EOF'
class FirstOverlay : public OverlayBase {
    void cleanup() override;
};
class SecondOverlay : public OverlayBase {
    void cleanup() override;
};
EOF
    put src/ui_overlay_pair.cpp <<'EOF'
void FirstOverlay::cleanup() {
    OverlayBase::cleanup();
}

void SecondOverlay::cleanup() {
    spdlog::trace("[Second] Cleanup");
}
void ThingOverlay::on_deactivate() {
    stop_scanning();
}
EOF
    put src/quiet.h <<'EOF'
/// on_deactivate() reaches this via the base.
class MigratedOverlay : public OverlayBase {
    void on_deactivating(DeactivateReason reason) override;
};
class ClockWidget : public PanelWidget {
    void on_deactivate() override;
};
class ViewLifecycleBase : public IPanelLifecycle {
    void on_deactivate(DeactivateReason reason) final;
};
EOF
    put src/quiet_views.h <<'EOF'
class ThingListView : public ContainerDeleteNet {
    void cleanup() {
        rows_.clear();
    }
};
void WizardThingStep::cleanup() {
    spdlog::trace("[WizardThing] Cleanup");
}
EOF
    run check_no_on_deactivate_overrides src
    [ "$status" -eq 1 ]
    contains "on_deactivating(DeactivateReason)" "$output"
    contains "ui_overlay_bad.h" "$output"
    contains "ui_overlay_pair.cpp" "$output"
    lacks "src/quiet" "$output"

    run check_overlay_cleanup_calls_base src
    [ "$status" -eq 1 ]
    contains "ui_overlay_bad.h:3" "$output"
    contains "ui_overlay_pair.cpp:5" "$output"
    lacks "ui_overlay_pair.cpp:1" "$output"
    lacks "src/quiet" "$output"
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

@test "the tool label gate reports hand-built labels and offsets, not gcode or wire ids" {
    local d="${BATS_TEST_TMPDIR}/labels"
    mkdir -p "$d"
    cat > "$d/a.cpp" <<'EOF'
void a(char* b, int i) { snprintf(b, 8, "T%d", i); }
void h(char* buf, int slot_index) { snprintf(buf, sizeof(buf), "Slot %d", slot_index + 1); }
void f(int gate_index) {
    int display_gate = gate_index + 1;
    do_other_work();
    snprintf(tmp, sizeof(tmp), lv_tr("Current: Gate %d"), display_gate);
}
EOF
    cat > "$d/ams_backend_quiet.cpp" <<'EOF'
void select_tool(int tool_number) {
    execute_gcode("T" + std::to_string(tool_number));
    wire_fields[tool_number + 1] = 0;
}
EOF
    run run_tool_label_gate "$d"
    [ "$status" -eq 1 ]
    contains "T%d" "$output"
    contains "slot_index + 1" "$output"
    contains "display_gate);" "$output"
    lacks "ams_backend_quiet" "$output"
}

getenv_pointer_live_across_setenv_files() {
    python3 scripts/check_source_rules.py --rule getenv-setenv "$@"
}

# A getenv() pointer read after a later setenv(). Each file is one shape:
# restored through the pointer, a declaration wrapped by clang-format, east
# const, auto* and auto, a use after the call on the same line (past a "//" in a
# string), a save and restore 70 lines apart, and everything on one line.
@test "the getenv/setenv gate reports every stale pointer shape" {
    local d="$BATS_TEST_TMPDIR"
    put "$d"/stale/restore.cpp <<'EOF'
TEST_CASE("restore") {
    const char* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    setenv("PATH", original, 1);
}
EOF
    put "$d"/stale/wrapped.cpp <<'EOF'
TEST_CASE("wrapped") {
    const char* original_environment_path =
        std::getenv("PATH");
    setenv("PATH", "", 1);
    setenv("PATH", original_environment_path, 1);
}
EOF
    put "$d"/stale/east_const.cpp <<'EOF'
TEST_CASE("east const") {
    char const* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    setenv("PATH", original, 1);
}
EOF
    put "$d"/stale/auto_star.cpp <<'EOF'
TEST_CASE("auto pointer") {
    auto* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    setenv("PATH", original, 1);
}
EOF
    put "$d"/stale/auto_value.cpp <<'EOF'
TEST_CASE("auto by value") {
    auto mode = std::getenv("HELIX_MODE");
    setenv("HELIX_MODE", "1", 1);
    use(mode);
}
EOF
    put "$d"/stale/same_line.cpp <<'EOF'
TEST_CASE("same line") {
    const char* base = std::getenv("HELIX_URL");
    setenv("HELIX_URL", "https://example.invalid/a//b", 1); if (base) { use(base); }
}
EOF
    {
        echo 'TEST_CASE("long span") {'
        echo '    const char* original = std::getenv("PATH");'
        echo '    setenv("PATH", "", 1);'
        for _ in $(seq 70); do echo ''; done
        echo '    setenv("PATH", original, 1);'
        echo '}'
    } > "$d"/stale/long.cpp
    put "$d"/stale/one_line.cpp <<'EOF'
TEST_CASE("one line") {
    const char* p = std::getenv("X"); setenv("X", "1", 1); use(p);
}
EOF
    put "$d"/stale/two_setenv.cpp <<'EOF'
TEST_CASE("two setenv") {
    const char* p = std::getenv("B");
    setenv("A", "1", 1); setenv("B", p, 1);
}
EOF
    run getenv_pointer_live_across_setenv_files "$d/stale"
    [ "$status" -eq 1 ]
    contains "std::string" "$output"
    local row file line
    for row in auto_star:4 auto_value:4 east_const:4 long:74 one_line:2 restore:4 same_line:3 two_setenv:3 wrapped:5; do
        file=${row%:*} line=${row#*:}
        grep -q "/$file\.cpp:2: .* is read at line $line," <<<"$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# Safe shapes: the value copied out or used before any setenv(), a read inside
# setenv()'s own parentheses, and a same-named thing that is not the capture
# (another function or method, a member, a log string, a comment, a qualified
# name, a later for-init).
@test "the getenv/setenv gate stays quiet on safe shapes" {
    local d="$BATS_TEST_TMPDIR"
    put "$d"/safe/copied.cpp <<'EOF'
TEST_CASE("copies the value out before the setenv") {
    std::string saved;
    if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
        saved = prev;
    }
    setenv("HELIX_CONFIG_DIR", "/tmp/x", 1);
    setenv("HELIX_CONFIG_DIR", saved.c_str(), 1);
}
EOF
    put "$d"/safe/immediate.cpp <<'EOF'
TEST_CASE("reads and decides in one breath") {
    const char* existing = getenv("HELIX_CACHE_DIR");
    if (!existing || existing[0] == '\0')
        setenv("HELIX_CACHE_DIR", "/tmp/x", 1);
}
EOF
    put "$d"/safe/shared_guard.cpp <<'EOF'
TEST_CASE("uses the shared guard") {
    helix::ScopedEnv env("PATH");
    setenv("PATH", "", 1);
}
EOF
    put "$d"/safe/shadow.cpp <<'EOF'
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
    put "$d"/safe/qualified.cpp <<'EOF'
TEST_CASE("a member access on another object") {
    const char* original = std::getenv("PATH");
    std::string saved = original;
    setenv("PATH", "", 1);
    REQUIRE(cfg.original == 1);
    setenv("PATH", saved.c_str(), 1);
}
EOF
    put "$d"/safe/commented.cpp <<'EOF'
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
    put "$d"/safe/url.cpp <<'EOF'
TEST_CASE("slashes inside a string literal") {
    const char* base = getenv("HELIX_URL");
    std::string saved = base;
    setenv("HELIX_URL", "https://example.invalid/a//b", 1);
    use(saved);
}
EOF
    put "$d"/safe/log_string.cpp <<'EOF'
TEST_CASE("mentions a name inside a log string") {
    const char* home = std::getenv("HOME");
    std::string saved = home;
    setenv("HOME", "/tmp/x", 1);
    log("could not expand $home in the config path");
    setenv("HOME", saved.c_str(), 1);
}
EOF
    put "$d"/safe/inline_methods.cpp <<'EOF'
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
    put "$d"/safe/reassert.cpp <<'EOF'
TEST_CASE("re-asserts the current value") {
    const char* cur = std::getenv("HELIX_MODE");
    setenv("HELIX_MODE", cur, 1);
}
EOF
    put "$d"/safe/auto_copy.cpp <<'EOF'
TEST_CASE("auto captured straight into owned storage") {
    auto existing = std::getenv("HELIX_CACHE_DIR");
    std::string saved = existing;
    setenv("HELIX_CACHE_DIR", "/tmp/x", 1);
    use(saved);
}
EOF
    put "$d"/safe/qualified_name.cpp <<'EOF'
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
    put "$d"/safe/wrapped_reassert.cpp <<'EOF'
TEST_CASE("re-asserts a long variable name") {
    const char* cur = std::getenv("HELIX_EXTENDED_CONFIGURATION_MODE");
    setenv("HELIX_EXTENDED_CONFIGURATION_MODE",
           cur,
           1);
}
EOF
    put "$d"/safe/wrapped_arg_use.cpp <<'EOF'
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
    put "$d"/safe/for_init.cpp <<'EOF'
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
    run getenv_pointer_live_across_setenv_files "$d/safe"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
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

@test "the boot-path and heap-walk lints report a planted break" {
    local f boot=firmware/helixscreen-esp32/components/helixapp/app_boot.cpp
    fixture_root
    for f in $ESP32_PER_EVENT_FILES; do printf 'int x = 0;\n' | put "$f"; done
    printf 'size_t n = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);\n' | put include/tinfl_inflate.h
    printf 'size_t b = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);\n' | put src/ui/print/ui_panel_print_status.cpp
    run lint_esp32_psram_walk
    [ "$status" -eq 1 ]
    contains "ui_panel_print_status.cpp" "$output"

    printf 'void register_wifi_device_flows();\nvoid register_led_device_flows();\nvoid register_builtin_guided_device_flows();\n' |
        put include/ui_guided_device_flow.h
    printf 'void (*const kFlows[])() = {\n    register_wifi_device_flows,\n};\n' |
        put src/ui/filament/ui_guided_device_flow.cpp
    printf '    register_builtin_guided_device_flows();\n' | put src/application/application_startup.cpp
    printf 'void boot() {}\n' | put "$boot"
    run lint_guided_device_flows
    [ "$status" -eq 1 ]
    contains "register_led_device_flows" "$output"
    contains "app_boot.cpp does not call" "$output"

    printf '    helix::register_custom_widgets();\n    helix::ui::register_plate_glow_widget();\n' |
        put src/application/application_startup.cpp
    printf '    ui_card_register();\n' | put "$boot"
    run lint_custom_widgets_shared
    [ "$status" -eq 1 ]
    contains "application_startup.cpp:2:" "$output"
    contains "app_boot.cpp does not call register_custom_widgets() once" "$output"
    contains "app_boot.cpp:1:" "$output"
}

# --- The driver ---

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
