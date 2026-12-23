// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_detail_gcode_download_integrity.cpp
 * @brief The detail view's shared gcode download, footer read and file scans
 *
 * MoonrakerAPIMock resolves transfers synchronously on the calling thread;
 * DelayedFileTransfers holds or fails them. HELIX_FORCE_GCODE_MEMORY_FAIL=1
 * keeps the gcode viewer's load out of the cases about the download and scan.
 */

#include "ui_callback_helpers.h"
#include "ui_gcode_viewer.h"
#include "ui_modal.h"
#include "ui_print_select_detail_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/delayed_file_transfers.h"
#include "../test_helpers/planted_gcode.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/scoped_macros_read.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "gcode_ops_detector.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_fetcher.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "macro_param_cache.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_start_checks.h"
#include "print_status_preview_decision.h"
#include "printer_state.h"
#include "test_helpers/scoped_env.h"
#include "tools_used_cache.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// No-op stand-ins for the print_file_detail.xml event callbacks (normally
/// registered by PrintSelectPanel's init_subjects — the fixture doesn't init
/// that panel, but the XML references them at create() time).
void detail_noop_cb(lv_event_t* /*e*/) {}

using CacheDirGuard = helix::test::ScopedCacheDir;

/// Resolve a test gcode asset the way MoonrakerAPIMock does (repo root,
/// build/, build/bin/ cwd fallbacks) so the test works from any of them.
std::string find_test_asset(const std::string& filename) {
    for (const auto& prefix : {"", "../", "../../"}) {
        std::string path = std::string(prefix) + "assets/test_gcodes/" + filename;
        if (std::filesystem::exists(path)) {
            return path;
        }
    }
    return {};
}

/// LVGL UI fixture + the mock API stack the detail view talks to,
/// with an
/// opt-in delayed-transfer seam (see DelayedFileTransfers).
class DetailDownloadFixture : public LVGLUITestFixture {
  public:
    DetailDownloadFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false); // no XML bindings in tests
        api_ = std::make_unique<DelayedMoonrakerAPIMock>(client_, state_, transfers_);

        register_xml_callbacks({
            {"on_print_select_detail_backdrop", detail_noop_cb},
            {"on_print_select_print_button", detail_noop_cb},
            {"on_print_select_delete_button", detail_noop_cb},
            {"on_print_select_more_button", detail_noop_cb},
            {"on_print_detail_back_clicked", detail_noop_cb},
            {"on_toggle_sliced_colors", detail_noop_cb},
            {"on_print_select_detail_objects", detail_noop_cb},
        });

        view_.init_subjects();
        REQUIRE(view_.create(test_screen()) != nullptr);
        view_.set_dependencies(api_.get(), &state_);

        ready_ = lv_xml_get_subject(nullptr, "detail_mapping_ready");
        REQUIRE(ready_ != nullptr);
    }

    ~DetailDownloadFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    // Destruction order is reverse-declaration: the view MUST be destroyed
    // before the printer state it observes (production reaches the same
    // ordering via the PrinterState singleton outliving the view).
    MoonrakerClientMock client_;
    PrinterState state_;
    DelayedFileTransfers transfers_{client_, ""};
    std::unique_ptr<MoonrakerAPIMock> api_;
    helix::ui::PrintSelectDetailView view_;
    lv_subject_t* ready_ = nullptr;

    /// The mock fires its transfer callbacks synchronously, but each hop
    /// through ensure_gcode_downloaded / finish_scan crosses the UpdateQueue
    /// via tok.defer — pump a few passes so the whole chain has run.
    void drain_queue_chain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Production close flow: go_back is deferred, so drain runs
    /// on_deactivate + the destroy-on-close callback before teardown.
    void pop_and_drain() {
        view_.hide();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Canonical shared-download path for `key`, as
    /// PrintSelectDetailView::canonical_gcode_path() names it.
    std::filesystem::path canonical_path_for(const std::string& key) const {
        return std::filesystem::path(::getenv("HELIX_CACHE_DIR")) / "gcode_temp" /
               helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, key);
    }

    bool ready() const {
        return lv_subject_get_int(ready_) == 1;
    }

    /// Open a test asset with no footer answer and wait for the whole-file scan.
    /// Returns the asset's size.
    size_t open_for_full_scan(const std::string& name, const std::vector<std::string>& colors) {
        const std::string asset = find_test_asset(name);
        REQUIRE_FALSE(asset.empty());
        const auto size = static_cast<size_t>(std::filesystem::file_size(asset));
        transfers_.fail_tail_reads = true;
        view_.show(name, "", "PLA", colors, {}, size, 42);
        drain_queue_chain();
        REQUIRE(wait_until([this]() { return ready(); }, 15000));
        return size;
    }
};

} // namespace

// The persistent cache holds only what a scan actually answered

TEST_CASE_METHOD(DetailDownloadFixture,
                 "failed shared download does not persist a tools-used cache entry",
                 "[print_select][detail_view][gcode_cache]") {
    CacheDirGuard guard;
    constexpr size_t kSize = 7777;
    constexpr time_t kMtime = 42;

    // Unknown filename: the mock fires on_error synchronously — the same
    // transient Moonraker failure the degrade path guards against.
    view_.show("no_such_mock_file.gcode", "", "PLA", {"#FF0000"}, {}, kSize, kMtime);
    drain_queue_chain();

    // The degrade path still resolves readiness (print gate must not hang)…
    REQUIRE(ready());

    // …but the empty set is NOT an answer about this file: nothing may be
    // persisted under its (path, size, mtime) key.
    auto& fresh = helix::tools_used_cache();
    REQUIRE(fresh.lookup("no_such_mock_file.gcode", {kSize, kMtime}) == std::nullopt);

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "successful scan of a zero-tool file persists the empty set",
                 "[print_select][detail_view][gcode_cache]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    const std::string asset = find_test_asset("3DBenchy.gcode");
    REQUIRE_FALSE(asset.empty()); // tests must run from repo/build cwd
    const auto benchy_size = static_cast<size_t>(std::filesystem::file_size(asset));
    constexpr time_t kMtime = 42;

    // Pins the whole-file scan path: 3DBenchy's footer WOULD answer {0}, so
    // without this the scan under test never runs.
    transfers_.fail_tail_reads = true;

    // 3DBenchy.gcode has no tool-change lines: a successful scan of it
    // returns an empty set — the legitimate single-extruder answer.
    view_.show("3DBenchy.gcode", "", "PLA", {"#FF0000"}, {}, benchy_size, kMtime);

    // Scan runs on the real slow lane; wait_until drains the queue each pass
    // so finish_scan's deferred body publishes readiness.
    REQUIRE(wait_until([this]() { return ready(); }, 15000));

    auto& fresh = helix::tools_used_cache();
    const auto got = fresh.lookup("3DBenchy.gcode", {benchy_size, kMtime});
    // The empty set must be a HIT, not a miss — else every open of every
    // single-extruder file re-scans, and the fix over-corrected.
    REQUIRE(got.has_value());
    REQUIRE(got->empty());

    pop_and_drain();
}

// Canonical disk probe and oversize-reject cleanup

TEST_CASE_METHOD(DetailDownloadFixture,
                 "stale on-disk copy with a mismatched size is re-downloaded",
                 "[print_select][detail_view][gcode_cache]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    // A truncated file at the canonical path, as an app kill mid-download leaves.
    const auto canonical = canonical_path_for("3DBenchy.gcode");
    std::filesystem::create_directories(canonical.parent_path());
    std::ofstream(canonical, std::ios::binary | std::ios::trunc) << "T0 ; partial";

    const size_t size = open_for_full_scan("3DBenchy.gcode", {"#FF0000"});

    REQUIRE(std::filesystem::exists(canonical));
    CHECK(std::filesystem::file_size(canonical) == size);

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "a footer read that cannot answer falls back to the full scan",
                 "[print_select][detail_view][gcode_footer]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    open_for_full_scan("u1_4color_ring.gcode", {"#E2DEDB", "#080A0D", "#F4C032", "#E72F1D"});

    CHECK(view_.get_tools_used() == std::set<int>{0, 1, 2, 3});
    CHECK(std::filesystem::exists(canonical_path_for("u1_4color_ring.gcode")));

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "oversize reject removes the canonical file once the scan no longer needs it",
                 "[print_select][detail_view][gcode_cache]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    const std::string asset = find_test_asset("3DBenchy.gcode");
    REQUIRE_FALSE(asset.empty());
    const auto benchy_size = static_cast<size_t>(std::filesystem::file_size(asset));
    constexpr time_t kMtime = 42;

    // Warm the tools-used cache: show() seeds the scan answer, so the
    // download serves the viewer alone — the reprint-of-an-oversize-file
    // leak scenario (every open re-downloads, viewer rejects, file lingers).
    {
        auto& warmer = helix::tools_used_cache();
        warmer.store("3DBenchy.gcode", {benchy_size, kMtime}, {0});
    }

    view_.show("3DBenchy.gcode", "", "PLA", {"#FF0000"}, {}, benchy_size, kMtime);
    REQUIRE(ready()); // cache hit seeded readiness before activation

    drain_queue_chain(); // activation → download → oversize reject → cleanup

    const auto canonical = canonical_path_for("3DBenchy.gcode");
    REQUIRE_FALSE(std::filesystem::exists(canonical));

    pop_and_drain();
}

// Readiness from the preflight timeout does not authorize removal

TEST_CASE_METHOD(DetailDownloadFixture,
                 "preflight timeout readiness does not authorize removing the file under a late "
                 "scan",
                 "[print_select][detail_view][gcode_cache]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    // u1_4color_ring.gcode carries standalone T0–T3 lines: a correct scan
    // yields {0,1,2,3}; a scan whose file was deleted mid-run yields {} —
    // distinguishable, unlike 3DBenchy's legitimate empty set.
    const std::string asset = find_test_asset("u1_4color_ring.gcode");
    REQUIRE_FALSE(asset.empty());
    const auto file_size = static_cast<size_t>(std::filesystem::file_size(asset));
    constexpr time_t kMtime = 42;
    const std::string key = "u1_4color_ring.gcode";

    // The hole, reproduced deterministically with a held transfer:
    //   1. hold the shared download open (slow oversize file over network)
    //   2. user taps Print → preflight timeout armed
    //   3. timeout expires (virtual clock) → done=true, scan NOT settled
    //   4. download finally completes → scan submits + viewer rejects oversize
    //   5. the reject must keep the file: the scanner is still reading it
    transfers_.hold_transfers = true;
    // The held whole-file transfer IS the mechanism here; a footer read would
    // settle the scan instantly and there would be no race left to test.
    transfers_.fail_tail_reads = true;

    // 1–2. Cold cache: activation queues BOTH waiters on the held transfer.
    view_.show(key, "", "PLA", {"#FF0000", "#00FF00", "#0000FF", "#FFFF00"}, {}, file_size, kMtime);
    drain_queue_chain();
    REQUIRE_FALSE(view_.is_preflight_ready()); // transfer held → nothing settled

    view_.run_when_preflight_ready([]() {}); // the Print tap → arms 8s timer

    // 3. Fire the safety timeout on the virtual clock.
    // (kPreflightReadyTimeoutMs is private — 8000ms, mirrored here.)
    process_lvgl(8500);
    // The timeout flips readiness for the gate (member, not the subject —
    // the timeout deliberately doesn't republish detail_mapping_ready).
    REQUIRE(view_.is_preflight_ready());
    // …while the scan is UNSETTLED — this combination is the hole.

    // 4. The slow network finishes (held transfer resolves on this thread;
    // its completion crosses the UpdateQueue, and the fan-out submits the
    // slow-lane scan BEFORE the viewer waiter evaluates the oversize reject).
    transfers_.release_held();
    drain_queue_chain();

    // 5. The reject must NOT have removed the file (gate reads settlement,
    // not readiness). Under the old gate (headless_scan_done_) the file is
    // gone here and the in-flight scan stores {} as authoritative.
    const auto canonical = canonical_path_for(key);
    REQUIRE(std::filesystem::exists(canonical));

    // The late scan runs against the INTACT file and persists the real set.
    REQUIRE(wait_until(
        [&]() {
            auto& fresh = helix::tools_used_cache();
            return fresh.lookup(key, {file_size, kMtime}).has_value();
        },
        15000));
    auto& fresh = helix::tools_used_cache();
    const auto got = fresh.lookup(key, {file_size, kMtime});
    REQUIRE(got.has_value());
    REQUIRE(*got == std::set<int>{0, 1, 2, 3});

    pop_and_drain();
}

// Footer read: the chips' answer without the whole-file download and parse

TEST_CASE_METHOD(DetailDownloadFixture,
                 "footer read answers tools_used and palette without downloading the whole file",
                 "[print_select][detail_view][gcode_footer]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    struct Row {
        const char* file;
        std::vector<std::string> colors;
        size_t end_from_eof; // gcode_end_byte as Moonraker reports it; 0 = not reported
        std::set<int> tools;
        uint32_t first_rgb; // straight out of the footer; 0 = not checked
    };
    const Row rows[] = {
        // The footer's usage line is `0.00, 0.00, 0.00, 0.00, 10.16`.
        {"ssr_heat_sink_orca.gcode",
         {"#FFFFFF", "#000000", "#00FFFF", "#DFDFDF", "#363636"},
         0,
         {4},
         0},
        // The usage line sits 26 KB from EOF, ahead of the reported end byte.
        {"u1_4color_ring.gcode",
         {"#E2DEDB", "#080A0D", "#F4C032", "#E72F1D"},
         30'000,
         {0, 1, 2, 3},
         0},
        // Moonraker forks that return no filament_colors.
        {"calicat_calico.gcode", {}, 0, {0}, 0xE7BD00u},
    };
    // Every whole-file transfer is held, so only the footer read can answer.
    transfers_.hold_transfers = true;
    for (const Row& row : rows) {
        INFO(row.file);
        const std::string asset = find_test_asset(row.file);
        REQUIRE_FALSE(asset.empty());
        const auto size = static_cast<size_t>(std::filesystem::file_size(asset));
        constexpr time_t kMtime = 4242;

        view_.show(row.file, "", "PLA", row.colors, {}, size, kMtime,
                   row.end_from_eof ? size - row.end_from_eof : 0);
        drain_queue_chain();

        REQUIRE(ready());
        CHECK(view_.get_tools_used() == row.tools);
        CHECK_FALSE(std::filesystem::exists(canonical_path_for(row.file)));
        // Persisted, so the next open renders final chips at once.
        const auto cached = helix::tools_used_cache().lookup(row.file, {size, kMtime});
        REQUIRE(cached.has_value());
        CHECK(*cached == row.tools);
        if (row.first_rgb) {
            const auto tools = view_.get_used_tool_info();
            REQUIRE(tools.size() == 1);
            CHECK(tools[0].color_rgb == row.first_rgb);
        }

        transfers_.release_held();
        pop_and_drain();
    }
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "an open with palette or grams outstanding issues one footer read",
                 "[print_select][detail_view][gcode_cache][footer]") {
    CacheDirGuard guard;
    // A loading preview viewer would spawn a parse thread that outlives the test.
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    const std::string asset = find_test_asset("3DBenchy.gcode");
    REQUIRE_FALSE(asset.empty());
    const auto size = static_cast<size_t>(std::filesystem::file_size(asset));
    struct Row {
        const char* name;
        time_t mtime; // its own cache version per row
        bool tools_cached;
        std::vector<std::string> colors;
    };
    const Row rows[] = {
        // The tool set answers neither the palette nor the grams.
        {"cached tool set, no palette", 42, true, {}},
        {"cold open with a palette", 43, false, {"#FF0000"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        if (row.tools_cached) {
            helix::tools_used_cache().store("3DBenchy.gcode", {size, row.mtime}, {0});
        }
        transfers_.tail_read_count = 0;

        view_.show("3DBenchy.gcode", "", "PLA", row.colors, {"PLA"}, size, row.mtime);
        drain_queue_chain();

        CHECK(transfers_.tail_read_count == 1);
        pop_and_drain();
    }
}

// A Print tap waits for the printer-stopping command check

namespace {

/// This printer's M729 is a macro that shuts it down.
struct StopMacroCache : helix::test::ScopedMacrosRead {
    StopMacroCache()
        : ScopedMacrosRead({{"gcode_macro M729",
                             {{"gcode", "{action_emergency_stop(\"M729 is not supported\")}"}}}},
                           {"M729"}) {}
};

} // namespace

TEST_CASE_METHOD(DetailDownloadFixture,
                 "A Print tap waits for the file scan's printer-stopping command check",
                 "[print_select][detail_view][printer_stop]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");
    StopMacroCache macros;

    // Tools scan settles, the operations scan is held, the tap waits; releasing
    // the scan releases the tap. Returns what the scan answered.
    const auto tap_before_scan = [this](const std::string& name, const std::string& content) {
        PlantedGcode file(name, "", content);
        transfers_.hold_partials = true;
        view_.show(name, "", "PLA", {"#FF0000"}, {}, content.size(), 42);
        REQUIRE(wait_until([this]() { return view_.is_preflight_ready(); }, 15000));
        REQUIRE_FALSE(view_.is_print_start_ready());

        int taps = 0;
        view_.run_when_preflight_ready([&taps]() { ++taps; });
        drain_queue_chain();
        CHECK(taps == 0);

        transfers_.release_held_partials();
        drain_queue_chain();
        CHECK(taps == 1);
        CHECK(view_.is_print_start_ready());

        const helix::PrinterStopCheck check =
            view_.get_prep_manager()->printer_stop_check_for(name);
        pop_and_drain();
        return check;
    };

    const std::string pid = std::to_string(::getpid());

    SECTION("then blocks on a file that calls one") {
        const auto check =
            tap_before_scan("printer_stop_calls_" + pid + ".gcode", "G28\nM729\nG1 X10 Y10 E1\n");
        REQUIRE(check.state == helix::PrinterStopCheck::State::Stops);
        CHECK(check.command == "M729");
        CHECK(check.line_number == 2);
        CHECK(check.stop_message == "M729 is not supported");
    }

    SECTION("an answer stops being current once the printer's macros change") {
        const std::string name = "printer_stop_regen_" + pid + ".gcode";
        const auto check = tap_before_scan(name, "G28\nM729\nG1 X10 Y10 E1\n");
        REQUIRE(check.state == helix::PrinterStopCheck::State::Stops);

        auto* prep = view_.get_prep_manager();
        REQUIRE(prep != nullptr);
        REQUIRE(prep->has_printer_stop_answer_for(name));

        // A reconnect re-reads the printer's macros, so the set the scan
        // answered against is no longer the set this printer has.
        helix::MacroParamCache::instance().clear();

        CHECK_FALSE(prep->has_printer_stop_answer_for(name));
        CHECK(prep->printer_stop_check_for(name).state == helix::PrinterStopCheck::State::NotRun);
    }
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "A Print tap waiting on the file scan still starts after the screensaver",
                 "[print_select][detail_view][printer_stop][suspend]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");
    StopMacroCache macros;
    const std::string content = "G28\nG1 X10 Y10 E1\n";
    PlantedGcode file("suspend_tap_" + std::to_string(::getpid()) + ".gcode", "", content);

    transfers_.hold_partials = true;
    view_.show(file.name(), "", "PLA", {"#FF0000"}, {}, content.size(), 42);
    REQUIRE(wait_until([this]() { return view_.is_preflight_ready(); }, 15000));
    REQUIRE_FALSE(view_.is_print_start_ready());

    int taps = 0;
    view_.run_when_preflight_ready([&taps]() { ++taps; });
    drain_queue_chain();
    REQUIRE(taps == 0);
    // A question the user was answering stays up too.
    view_.show_delete_confirmation(file.name());
    REQUIRE_FALSE(ModalStack::instance().empty());

    view_.on_deactivate(DeactivateReason::Suspended);
    transfers_.release_held_partials();
    drain_queue_chain();
    view_.on_activate();
    drain_queue_chain();

    CHECK(taps == 1);
    CHECK_FALSE(ModalStack::instance().empty());
    view_.hide_delete_confirmation();
    pop_and_drain();
}

namespace {

/// A file on a "stick" this process owns, outside the mock's gcodes root.
struct StickFile {
    std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("detail_usb_stick_" + std::to_string(::getpid()));
    std::filesystem::path path;
    StickFile(const std::string& name, const std::string& content) : path(dir / name) {
        std::filesystem::create_directories(dir);
        std::ofstream(path, std::ios::binary) << content;
    }
    ~StickFile() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace

// Files with nothing for the viewer to draw keep the thumbnail
// (prestonbrown/helixscreen#1713)

namespace {
int subject_int(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}
} // namespace

TEST_CASE_METHOD(DetailDownloadFixture,
                 "A .3mf project reads none of its bytes and still fetches metadata",
                 "[print_select][detail_view][qidi_3mf]") {
    CacheDirGuard guard;
    // A printer that reads .3mf archives itself, and so reports their metadata.
    helix::ScopedEnv native("HELIX_MOCK_3MF_METADATA", "1");
    const std::string name = "qidi_" + std::to_string(::getpid()) + " (PETG).gcode.3mf";
    const std::string zip = std::string("PK\x03\x04", 4) + "not gcode";
    PlantedGcode file(name, "", zip);

    view_.show(name, "", "PETG", {"#FF0000"}, {}, zip.size(), 42);
    drain_queue_chain();

    // A zip has no G-code for the viewer, the tools scan or the operations scan.
    CHECK(transfers_.download_count == 0);
    CHECK(transfers_.tail_read_count == 0);
    CHECK(transfers_.partial_read_count == 0);

    // Nothing is left pending: a Print tap is not held on a scan that never runs.
    CHECK(view_.is_print_start_ready());
    CHECK(view_.get_prep_manager()->printer_stop_check_for(name).state ==
          helix::PrinterStopCheck::State::NotRun);

    CHECK(subject_int("detail_gcode_viewer_mode") == helix::ui::kPreviewModeThumbnail);
    CHECK(subject_int("detail_gcode_loading") == 0);

    const auto metadata = view_.get_file_metadata();
    REQUIRE(metadata.has_value());
    REQUIRE(metadata->filament_weight_total > 0.0);

    helix::PrintStartContext ctx;
    ctx.metadata = metadata;
    SlotInfo spool;
    spool.remaining_weight_g = 0.5f;
    ctx.external_spool = spool;
    const auto shortfall = helix::insufficient_spool_weight_in(ctx);
    REQUIRE(shortfall.has_value());
    CHECK(shortfall->first == Catch::Approx(metadata->filament_weight_total));

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "A second file opened after one with a bed mesh gets its own operations answer",
                 "[print_select][detail_view][qidi_3mf][usb]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");
    const std::string pid = std::to_string(::getpid());
    const std::string first = "embedded_mesh_" + pid + ".gcode";
    const std::string gcode = "G28\nBED_MESH_CALIBRATE\nG1 X10 Y10 E1\n";
    PlantedGcode gcode_file(first, "", gcode);
    const std::string zip = std::string("PK\x03\x04", 4) + "not gcode";
    const std::string zip_name = "qidi_" + pid + ".gcode.3mf";
    PlantedGcode zip_file(zip_name, "", zip);
    // Same name as the printer file, on a USB stick.
    const std::string stick_gcode = "G28\nG1 X10 Y10 E1\n";
    StickFile stick(first, stick_gcode);

    struct Row {
        const char* name;
        std::string file;
        std::string usb_path;
        size_t size;
    };
    const Row rows[] = {
        {".3mf", zip_name, "", zip.size()},
        {"USB file", first, stick.path.string(), stick_gcode.size()},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        view_.show(first, "", "PLA", {"#FF0000"}, {}, gcode.size(), 42);
        auto* prep = view_.get_prep_manager();
        REQUIRE(prep != nullptr);
        REQUIRE(wait_until([&]() { return prep->has_scan_result_for(first); }, 15000));
        REQUIRE(prep->get_scan_result()->has_operation(helix::gcode::OperationType::BED_MESH));
        pop_and_drain();

        view_.show(row.file, "", "PLA", {"#FF0000"}, {}, row.size, 42, 0, row.usb_path);
        prep = view_.get_prep_manager();
        REQUIRE(prep != nullptr);
        const std::string& key = row.usb_path.empty() ? row.file : row.usb_path;
        REQUIRE(wait_until([&]() { return prep->has_scan_result_for(key); }, 15000));
        drain_queue_chain();

        // Every reader of the scan cache (ops to disable, plugin requirement,
        // capability matrix, modify-and-print) sees the second file's answer.
        REQUIRE(prep->get_scan_result().has_value());
        CHECK_FALSE(prep->get_scan_result()->has_operation(helix::gcode::OperationType::BED_MESH));
        pop_and_drain();
    }
}

TEST_CASE_METHOD(DetailDownloadFixture, "A G-code file with no layers keeps the thumbnail",
                 "[print_select][detail_view][qidi_3mf]") {
    CacheDirGuard guard;
    const std::string name = "no_layers_" + std::to_string(::getpid()) + ".gcode";
    const std::string content = "M117 nothing to print\nG28\n";
    PlantedGcode file(name, "", content);

    view_.show(name, "", "PLA", {"#FF0000"}, {}, content.size(), 42);
    REQUIRE(wait_until([this]() { return view_.is_gcode_loaded(); }, 15000));
    drain_queue_chain();

    CHECK(subject_int("detail_gcode_viewer_mode") == helix::ui::kPreviewModeThumbnail);
    CHECK(subject_int("detail_viewer_first_frame") == 0);

    pop_and_drain();
}

// USB files: Moonraker has no copy until one is printed

TEST_CASE_METHOD(DetailDownloadFixture, "A USB file is read from the stick, never from Moonraker",
                 "[print_select][detail_view][usb]") {
    CacheDirGuard guard;
    const std::string name = "stick_part.gcode";
    const std::string content =
        "G28\nBED_MESH_CALIBRATE\n;LAYER:0\nG1 Z0.2 F600\nG1 X10 Y10 E1\nG1 X20 Y10 E2\n"
        ";LAYER:1\nG1 Z0.4\nG1 X10 Y20 E3\n";
    StickFile stick(name, content);

    view_.show(name, "", "PLA", {"#FF0000"}, {}, content.size(), 42, 0, stick.path.string());
    auto* prep = view_.get_prep_manager();
    REQUIRE(prep != nullptr);
    REQUIRE(wait_until(
        [&]() {
            return view_.is_gcode_loaded() && ready() &&
                   prep->has_scan_result_for(stick.path.string());
        },
        15000));
    drain_queue_chain();

    CHECK(prep->get_scan_result()->has_operation(helix::gcode::OperationType::BED_MESH));
    CHECK(transfers_.download_count == 0);
    CHECK(transfers_.tail_read_count == 0);
    CHECK(transfers_.partial_read_count == 0);

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture, "An unreadable USB file asks Moonraker for nothing",
                 "[print_select][detail_view][usb]") {
    CacheDirGuard guard;
    const std::string name = "gone_from_stick.gcode";
    const std::string missing =
        (std::filesystem::temp_directory_path() / ("no_stick_" + std::to_string(::getpid())) / name)
            .string();

    view_.show(name, "", "PLA", {"#FF0000"}, {}, 1234, 42, 0, missing);
    auto* prep = view_.get_prep_manager();
    REQUIRE(prep != nullptr);
    REQUIRE(
        wait_until([&]() { return ready() && prep->has_printer_stop_answer_for(missing); }, 15000));
    drain_queue_chain();

    CHECK(transfers_.download_count == 0);
    CHECK(transfers_.tail_read_count == 0);
    CHECK(transfers_.partial_read_count == 0);
    CHECK(prep->printer_stop_check_for(missing).state == helix::PrinterStopCheck::State::NotRun);

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "A USB file's operations scan does not wait on the slow lane",
                 "[print_select][detail_view][usb]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");
    const std::string name = "busy_lane_" + std::to_string(::getpid()) + ".gcode";
    const std::string content = "G28\nBED_MESH_CALIBRATE\nG1 X10 Y10 E1\n";
    StickFile stick(name, content);

    // A long upload holding the slow lane's single worker.
    std::promise<void> release;
    std::shared_future<void> upload_done = release.get_future().share();
    helix::http::HttpExecutor::slow().submit([upload_done] { upload_done.wait(); });

    view_.show(name, "", "PLA", {"#FF0000"}, {}, content.size(), 42, 0, stick.path.string());
    auto* prep = view_.get_prep_manager();
    REQUIRE(prep != nullptr);
    CHECK(
        wait_until([&]() { return prep->has_printer_stop_answer_for(stick.path.string()); }, 5000));

    release.set_value();
    REQUIRE(wait_until([this]() { return ready(); }, 15000));
    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "A transport without local copies or tail reads is asked for neither",
                 "[print_select][detail_view][gcode_footer]") {
    CacheDirGuard guard;
    const std::string asset = find_test_asset("u1_4color_ring.gcode");
    REQUIRE_FALSE(asset.empty());
    const auto size = static_cast<size_t>(std::filesystem::file_size(asset));
    transfers_.local_copies = false;
    transfers_.tail_reads = false;

    view_.show("u1_4color_ring.gcode", "", "PLA", {}, {}, size, 4242, size - 30'000);
    drain_queue_chain();

    CHECK(transfers_.download_count == 0);
    CHECK(transfers_.tail_read_count == 0);
    // The operations scan reads the file's head, which such a transport serves.
    CHECK(transfers_.partial_read_count >= 1);
    // The palette question is settled as unknown instead of left waiting.
    CHECK(ready());
    CHECK(subject_int("detail_gcode_viewer_mode") == helix::ui::kPreviewModeThumbnail);

    pop_and_drain();
}

TEST_CASE_METHOD(DetailDownloadFixture,
                 "DetailView preserves the shared cache file on print start and respects leases",
                 "[print_select][detail_view][gcode_cache]") {
    CacheDirGuard guard;
    helix::ScopedEnv mem_fail("HELIX_FORCE_GCODE_MEMORY_FAIL", "1");

    const std::string asset = find_test_asset("u1_4color_ring.gcode");
    REQUIRE_FALSE(asset.empty());
    const auto size = static_cast<size_t>(std::filesystem::file_size(asset));
    const std::string key = "u1_4color_ring.gcode";
    const auto cached = canonical_path_for(key);

    // A failed tail read forces the whole-file download into gcode_temp.
    transfers_.fail_tail_reads = true;
    const auto open_and_wait = [&](time_t mtime) {
        view_.show(key, "", "PLA", {"#E2DEDB", "#080A0D", "#F4C032", "#E72F1D"}, {}, size, mtime);
        drain_queue_chain();
        REQUIRE(wait_until([this]() { return ready(); }, 15000));
        REQUIRE(std::filesystem::exists(cached));
    };

    SECTION("closing normally deletes the cached file on teardown") {
        open_and_wait(4243);

        pop_and_drain();
        process_lvgl(300);

        CHECK_FALSE(std::filesystem::exists(cached));
    }

    SECTION("hiding for a print start parks a bounded file-only lease that reclaims on expiry") {
        open_and_wait(4244);

        view_.hold_picks_for_start(true);
        pop_and_drain();
        process_lvgl(300);

        // Kept on disk under the parked handoff slot's lease while PrintStatus
        // transitions, then reclaimed automatically when the 15s slot expires
        // without PrintStatus taking ownership (no unowned temp leak).
        CHECK(helix::ui::gcode_viewer_has_handoff_for(key));
        CHECK(std::filesystem::exists(cached));

        process_lvgl(15100);
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for(key));
        CHECK_FALSE(std::filesystem::exists(cached));
    }

    SECTION("closing normally respects another owner's preview cache lease") {
        open_and_wait(4245);

        helix::gcode::PreviewCacheLease print_status_lease(cached.string());
        pop_and_drain();
        process_lvgl(300);

        CHECK(std::filesystem::exists(cached));
        CHECK(print_status_lease.release_and_try_remove());
        CHECK_FALSE(std::filesystem::exists(cached));
    }
}
