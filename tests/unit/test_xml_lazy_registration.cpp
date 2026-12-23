// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Components register the first time something names them
// (helix::register_xml_on_first_use), so these tests point the asset root at a
// scratch ui_xml/ tree whose components nothing registers up front.

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "core/data_root_resolver.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "memory_utils.h"
#include "xml_hot_reloader.h"
#include "xml_registration.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

extern "C" {
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component_private.h"
}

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
