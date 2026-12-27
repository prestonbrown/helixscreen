// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "core/data_root_resolver.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component_private.h"
#include "memory_utils.h"
#include "xml_hot_reloader.h"
#include "xml_registration.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

namespace {

/// Registry membership asked without lv_xml_component_get_scope(), which would load.
bool is_registered(const char* name) {
    struct Probe {
        const char* name;
        bool found;
    } probe{name, false};
    lv_xml_component_foreach(
        [](const char* n, void* ud) {
            auto* p = static_cast<Probe*>(ud);
            if (std::strcmp(n, p->name) == 0)
                p->found = true;
        },
        &probe);
    return probe.found;
}

std::string component_with_label(const std::string& text) {
    return "<component><view extends=\"lv_obj\"><lv_label name=\"probe_label\" text=\"" + text +
           "\"/></view></component>";
}

std::string label_text(lv_obj_t* root) {
    auto* label = lv_obj_find_by_name(root, "probe_label");
    return label ? lv_label_get_text(label) : "<no probe_label>";
}

class LazyXmlFixture : public XMLTestFixture {
  public:
    LazyXmlFixture()
        : saved_root_(helix::asset_root()),
          root_(fs::temp_directory_path() /
                ("helix_lazy_xml_" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(root_ / "ui_xml" / "components");
        helix::set_asset_root(root_.string());
    }

    ~LazyXmlFixture() override {
        helix::set_asset_root(saved_root_);
        std::error_code ec;
        fs::remove_all(root_, ec);
    }

    void write(const std::string& rel, const std::string& content) {
        std::ofstream(root_ / "ui_xml" / rel) << content;
    }

    /// Rewrite with a later mtime than the hot reloader recorded.
    void rewrite(const std::string& rel, const std::string& content) {
        auto path = root_ / "ui_xml" / rel;
        auto before = fs::last_write_time(path);
        write(rel, content);
        fs::last_write_time(path, before + std::chrono::seconds(2));
    }

    std::string xml_dir() const {
        return (root_ / "ui_xml").string();
    }

  private:
    std::string saved_root_;
    fs::path root_;
};

} // namespace

// Tests for XmlHotReloader — file scanning, mtime tracking, change detection
//
// Uses temp directories with real XML files to test the polling/detection logic
// without needing LVGL initialized. The reload callback injection lets us verify
// that changes are detected and the correct component names are derived.

class XmlHotReloaderTestAccess {
  public:
    static std::string component_name_from_path(const fs::path& path) {
        return helix::XmlHotReloader::component_name_from_path(path);
    }

    static const auto& file_to_lvgl_path(const helix::XmlHotReloader& hr) {
        return hr.file_to_lvgl_path_;
    }
};

// Fixture: temp directory with XML files

class HotReloadFixture {
  public:
    HotReloadFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_hot_reload_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);
    }

    ~HotReloadFixture() {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    void write(const std::string& rel, const std::string& content = "<component/>") {
        const fs::path path = temp_dir_ / rel;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << content;
    }

    /// Write `content` with a later mtime than the file had.
    void rewrite(const std::string& rel,
                 const std::string& content = "<component><view/></component>") {
        // Renamed into place with its final time: a poll must never see the write and the
        // time change as two edits.
        const auto before = fs::last_write_time(temp_dir_ / rel);
        write(rel + ".new", content);
        fs::last_write_time(temp_dir_ / (rel + ".new"), before + std::chrono::seconds(2));
        fs::rename(temp_dir_ / (rel + ".new"), temp_dir_ / rel);
    }

    /// Start a reloader that only scans when told to, recording what it reloads.
    void start_manual(helix::XmlHotReloader& hr) {
        hr.set_reload_callback(
            [this](const std::string& name, const std::string&) { reloaded_.push_back(name); });
        hr.start({temp_dir_.string()}, 10000);
    }

    fs::path temp_dir_;
    std::vector<std::string> reloaded_;
};

TEST_CASE_METHOD(HotReloadFixture, "the first scan tracks the XML files of a tree",
                 "[hot-reload]") {
    write("panel.xml");
    write("components/nozzle_icon.xml");
    write("ultrawide/home_panel.xml");
    write("translations/en.xml"); // skipped
    write("readme.md", "# readme");

    helix::XmlHotReloader hr;
    // FIXED_TMP_OK: read-only input: the directory does not exist
    hr.start({temp_dir_.string(), "/tmp/nonexistent_dir_12345"}, 10000);
    hr.stop();

    CHECK(hr.tracked_file_count() == 3);
    for (const auto& [abs_path, lvgl_path] : XmlHotReloaderTestAccess::file_to_lvgl_path(hr)) {
        CAPTURE(abs_path);
        CHECK(lvgl_path.substr(0, 2) == "A:");
    }
}

TEST_CASE_METHOD(HotReloadFixture, "the poll thread reloads the files that changed",
                 "[hot-reload]") {
    write("panel_a.xml");
    write("components/panel_b.xml");
    write("panel_c.xml");

    std::mutex mtx;
    std::vector<std::pair<std::string, std::string>> seen;
    helix::XmlHotReloader hr;
    hr.set_reload_callback([&](const std::string& name, const std::string& path) {
        std::lock_guard<std::mutex> lock(mtx);
        seen.emplace_back(name, path);
    });
    hr.start({temp_dir_.string()}, 20);
    rewrite("panel_a.xml");
    rewrite("components/panel_b.xml");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (seen.size() >= 2) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    hr.stop();

    std::sort(seen.begin(), seen.end());
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].first == "panel_a");
    CHECK(seen[1].first == "panel_b");
    CHECK(seen[1].second.substr(0, 2) == "A:");
    CHECK(seen[1].second.find("panel_b.xml") != std::string::npos);
}

TEST_CASE_METHOD(HotReloadFixture, "a manual scan reloads each change once", "[hot-reload]") {
    write("manual.xml");
    write("ephemeral.xml");

    std::vector<std::string> after;
    helix::XmlHotReloader hr;
    hr.set_after_reload_callback([&](const std::string& name) { after.push_back(name); });
    start_manual(hr);
    hr.stop();

    hr.scan_and_reload();
    CHECK(reloaded_.empty());

    fs::remove(temp_dir_ / "ephemeral.xml");
    rewrite("manual.xml");
    hr.scan_and_reload();
    hr.scan_and_reload();

    CHECK(reloaded_ == std::vector<std::string>{"manual"});
    CHECK(after == std::vector<std::string>{"manual"});
}

TEST_CASE_METHOD(HotReloadFixture, "globals.xml and marked components are never reloaded",
                 "[hot-reload]") {
    // globals owns every XML subject and the runtime theme constants, so unregistering it
    // frees storage LVGL does not own. A panel marks the component it injects constants into.
    helix::keep_xml_component_registered("kept_probe");
    write("globals.xml");
    write("kept_probe.xml");
    write("home_panel.xml");

    helix::XmlHotReloader hr;
    start_manual(hr);
    for (int round = 0; round < 2; ++round) { // the skip is permanent, not one poll long
        rewrite("globals.xml");
        rewrite("kept_probe.xml");
        rewrite("home_panel.xml");
        hr.scan_and_reload();
    }
    hr.stop();

    CHECK(reloaded_ == std::vector<std::string>{"home_panel", "home_panel"});
}

TEST_CASE_METHOD(HotReloadFixture, "stop does not wait out the poll interval", "[hot-reload]") {
    // Shutdown runs stop() from the destructor.
    write("panel.xml");

    helix::XmlHotReloader hr;
    hr.stop(); // without a start
    hr.start({temp_dir_.string()}, 10000);
    REQUIRE(hr.is_running());
    // Let the poll thread park in its wait; before that it exits without waiting.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const auto t0 = std::chrono::steady_clock::now();
    hr.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
    CHECK_FALSE(hr.is_running());
    hr.stop(); // again
    CHECK_FALSE(hr.is_running());
}

// helix::snapshot_borrowed_subjects() / restore_borrowed_subjects() -- the
// HelixScreen half of the hot-reload subject round trip.
//
// A component scope gets subjects from two places:
//   owned    -- the XML parser allocated the lv_subject_t for a `<subject>` /
// `<subject_expr>` element; the scope frees it at teardown.
//   borrowed -- C++ called lv_xml_register_subject() with a pointer to storage
// it owns (a `static inline lv_subject_t` member, a manager-owned
// field, ...). The scope holds the pointer only.
//
// The ENGINE-side provenance rules -- that teardown must not free or deinit a
// borrowed subject, that it must free an owned one, that unregister behaves
// per-provenance -- migrated to the standalone helix-xml suite, in
// lib/helix-xml/tests/cases/test_subject_provenance.c. That file also covers the
// reload round trip, but with its own local snapshot_borrowed()/restore_borrowed()
// helpers: the engine suite cannot link HelixScreen code, so it pins the engine
// CONTRACT, not our implementation of it.
//
// This test is the other side of that seam. It drives the real
// src/application/xml_hot_reloader.cpp functions -- the ones XmlHotReloader
// actually calls on the LVGL thread around a re-registration -- and is the only
// coverage they have. Its real trigger: HELIX_HOT_RELOAD saving
// ui_xml/runout_guidance_modal.xml, whose scope borrows
// RunoutGuidanceModal::resume_blocked_subject_ / autofeed_capable_subject_. If
// the snapshot misses them or the restore fails to re-register, the component
// comes back live but inert -- every bind_* naming a borrowed subject silently
// resolves to nothing.

extern "C" {}

TEST_CASE_METHOD(LVGLTestFixture,
                 "hot-reload cycle re-registers borrowed subjects into the fresh scope",
                 "[xml][hotreload]") {
    // What ui_xml/runout_guidance_modal.xml looks like to the reloader: some
    // XML-declared subjects, plus C++-registered ones bound by the view.
    const char* v1 = "<component>"
                     "  <subjects>"
                     "    <subject name='xml_owned' type='int' value='3'/>"
                     "  </subjects>"
                     "  <view>"
                     "    <lv_obj name='box'>"
                     "      <bind_flag_if_eq subject='cpp_flag' flag='hidden' ref_value='1'/>"
                     "    </lv_obj>"
                     "  </view>"
                     "</component>";
    const char* v2 = "<component>"
                     "  <subjects>"
                     "    <subject name='xml_owned' type='int' value='4'/>"
                     "  </subjects>"
                     "  <view>"
                     "    <lv_obj name='box' style_pad_all='8'>"
                     "      <bind_flag_if_eq subject='cpp_flag' flag='hidden' ref_value='1'/>"
                     "    </lv_obj>"
                     "  </view>"
                     "</component>";

    REQUIRE(lv_xml_register_component_from_data("t_reload_rt", v1) == LV_RESULT_OK);

    helix::Subject cpp_flag; // C++-owned storage, as a modal's static member would be
    cpp_flag.init_int(0);
    REQUIRE(lv_xml_register_subject(lv_xml_component_get_scope("t_reload_rt"), "cpp_flag",
                                    &cpp_flag) == LV_RESULT_OK);

    // Sanity: v1 resolves both provenances.
    lv_xml_component_scope_t* scope = lv_xml_component_get_scope("t_reload_rt");
    REQUIRE(lv_xml_get_subject(scope, "cpp_flag") == &cpp_flag);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(scope, "xml_owned")) == 3);

    // --- the reload cycle XmlHotReloader runs on the LVGL thread ---
    auto borrowed = helix::snapshot_borrowed_subjects("t_reload_rt");
    REQUIRE(borrowed.size() == 1);
    REQUIRE(borrowed[0].first == "cpp_flag");
    REQUIRE(borrowed[0].second == &cpp_flag);

    REQUIRE(lv_xml_component_unregister("t_reload_rt") == LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_data("t_reload_rt", v2) == LV_RESULT_OK);
    REQUIRE(helix::restore_borrowed_subjects("t_reload_rt", borrowed) == 1);
    // --- end of cycle ---

    // Deliberately no `fresh != scope` assertion: the old scope really is freed,
    // and the allocator hands the same block straight back, so the pointers
    // routinely match. The re-parsed value below is the honest proof of a fresh
    // registration.
    lv_xml_component_scope_t* fresh = lv_xml_component_get_scope("t_reload_rt");
    REQUIRE(fresh != nullptr);

    // The XML-declared subject was re-parsed from v2 (new object, new value).
    lv_subject_t* xml_owned = lv_xml_get_subject(fresh, "xml_owned");
    REQUIRE(xml_owned != nullptr);
    REQUIRE(lv_subject_get_int(xml_owned) == 4);

    // The borrowed subject is the SAME object, still resolvable by name — this
    // is what keeps the reloaded component's bind_* wiring alive.
    REQUIRE(lv_xml_get_subject(fresh, "cpp_flag") == &cpp_flag);

    // And it actually binds: an instance created from the reloaded definition
    // must react to the C++-owned subject.
    lv_obj_t* inst =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "t_reload_rt", nullptr));
    REQUIRE(inst != nullptr);
    lv_obj_t* box = lv_obj_find_by_name(inst, "box");
    REQUIRE(box != nullptr);

    lv_subject_set_int(&cpp_flag, 1);
    REQUIRE(lv_obj_is_hidden(box));
    lv_subject_set_int(&cpp_flag, 0);
    REQUIRE_FALSE(lv_obj_is_hidden(box));

    lv_obj_delete(inst);
    REQUIRE(lv_xml_component_unregister("t_reload_rt") == LV_RESULT_OK);
}

// Components register the first time something names them
// (helix::register_xml_on_first_use), so these tests point the asset root at a
// scratch ui_xml/ tree whose components nothing registers up front.

extern "C" {}

TEST_CASE_METHOD(LazyXmlFixture, "hot reload covers opened, unopened and newly named components",
                 "[xml][lazy][hotreload]") {
    write("lazy_probe_reload.xml", component_with_label("v1"));
    write("lazy_probe_unopened.xml", component_with_label("v1"));
    write("lazy_probe_host.xml", component_with_label("host"));
    write("components/lazy_probe_added.xml", component_with_label("added"));
    REQUIRE(lv_xml_create(test_screen(), "lazy_probe_reload", nullptr) != nullptr);

    helix::XmlHotReloader hr;
    std::vector<std::string> reloaded;
    lv_obj_t* rebuilt = nullptr;
    hr.set_after_reload_callback([&](const std::string& name) {
        reloaded.push_back(name);
        // The rebuild NavigationManager runs after a reload is a fresh lv_xml_create().
        if (name == "lazy_probe_host") {
            rebuilt = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), name.c_str(), nullptr));
        }
    });
    hr.start({xml_dir()}, 60000);
    rewrite("lazy_probe_reload.xml", component_with_label("v2"));
    rewrite("lazy_probe_unopened.xml", component_with_label("v2"));
    rewrite("lazy_probe_host.xml", "<component><view extends=\"lv_obj\">"
                                   "<lazy_probe_added name=\"added\"/></view></component>");
    REQUIRE_FALSE(is_registered("lazy_probe_added"));
    hr.scan_and_reload();
    hr.stop();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(reloaded.size() == 3);
    // The unopened one was saved before anything created it: the reload registers the new copy.
    for (const char* name : {"lazy_probe_reload", "lazy_probe_unopened"}) {
        CAPTURE(name);
        auto* obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), name, nullptr));
        REQUIRE(obj != nullptr);
        CHECK(label_text(obj) == "v2");
    }
    REQUIRE(rebuilt != nullptr);
    auto* added = lv_obj_find_by_name(rebuilt, "added");
    REQUIRE(added != nullptr);
    CHECK(label_text(added) == "added");
}

TEST_CASE_METHOD(LazyXmlFixture, "a component no widget uses goes once overlay closes settle",
                 "[xml][lazy]") {
    write("lazy_probe_closed.xml", component_with_label("closed"));
    auto* obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "lazy_probe_closed", nullptr));
    REQUIRE(obj != nullptr);
    lv_obj_delete(obj);
    REQUIRE(is_registered("lazy_probe_closed"));

    NavigationManagerTestAccess::request_heap_trim(NavigationManager::instance());
    process_lvgl(static_cast<int>(helix::kHeapTrimSettleMs) - 500);
    CHECK(is_registered("lazy_probe_closed"));
    process_lvgl(1000);
    CHECK_FALSE(is_registered("lazy_probe_closed"));
}

TEST_CASE_METHOD(LazyXmlFixture,
                 "a layout change keeps a component with a live instance, a C++ subject or a "
                 "borrowed style",
                 "[xml][lazy]") {
    write("lazy_probe_live.xml", component_with_label("base"));
    write("lazy_probe_cpp_subject.xml", component_with_label("x"));
    write("lazy_probe_lender.xml", "<component><styles><style name=\"lent\" radius=\"7\"/>"
                                   "</styles><view extends=\"lv_obj\"/></component>");
    write("lazy_probe_borrower.xml", "<component><view extends=\"lv_obj\">"
                                     "<style name=\"lazy_probe_lender.lent\"/></view></component>");

    auto* live = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "lazy_probe_live", nullptr));
    REQUIRE(live != nullptr);
    for (const char* name : {"lazy_probe_cpp_subject", "lazy_probe_borrower"}) {
        lv_obj_delete(static_cast<lv_obj_t*>(lv_xml_create(test_screen(), name, nullptr)));
    }
    lv_xml_component_scope_t* holder = lv_xml_component_find_scope("lazy_probe_cpp_subject");
    REQUIRE(holder != nullptr);
    static helix::Subject subject;
    subject.init_int(0);
    REQUIRE(lv_xml_register_subject(holder, "lazy_probe_cpp_value", &subject) == LV_RESULT_OK);
    lv_xml_component_scope_t* instanced = lv_xml_component_find_scope("lazy_probe_live");
    lv_xml_component_scope_t* lender = lv_xml_component_find_scope("lazy_probe_lender");
    REQUIRE(lender != nullptr);
    REQUIRE(lender->instance_cnt == 0);

    write("lazy_probe_live.xml", component_with_label("changed"));
    helix::unregister_idle_xml_components();

    CHECK(lv_xml_component_find_scope("lazy_probe_live") == instanced);
    CHECK(label_text(live) == "base");
    CHECK(lv_xml_component_find_scope("lazy_probe_cpp_subject") == holder);
    CHECK(lv_xml_component_find_scope("lazy_probe_lender") == lender);

    lv_xml_component_unregister("lazy_probe_cpp_subject");
    subject.reset();
}
