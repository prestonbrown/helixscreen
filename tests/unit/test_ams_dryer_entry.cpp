// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_dryer_entry.cpp
 * @brief The filament panel's "Dryers" entry shows only while a standalone dryer exists and
 * the filament system has no box entry of its own.
 *
 * Run with: ./build/bin/helix-tests "[ams][dryer_entry]"
 */

#include "ui_ams_dryer_entry.h"

#include "../test_fixtures.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "standalone_dryer.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

/// A filament system that reports no environment zone, as an IFS does.
class NoZoneMock : public AmsBackendMock {
  public:
    NoZoneMock() : AmsBackendMock(4) {}
    std::vector<printer::EnvironmentZone> get_environment_zones(int) const override {
        return {};
    }
};

constexpr const char* kOwner = "plugin:entry-test";

struct EntryRig {
    EntryRig() {
        AmsState::instance().deinit_subjects();
        standalone_dryer::StandaloneDryerRegistry::instance().init_subjects();
    }
    ~EntryRig() {
        auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
        registry.remove_owner(kOwner);
        registry.deinit_subjects();
        AmsState::instance().set_backend(nullptr);
    }

    void install(std::unique_ptr<AmsBackendMock> backend) {
        REQUIRE(backend->start().success());
        AmsState::instance().set_backend(std::move(backend));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        ams_dryer_entry_init_subjects();
    }

    static void add_dryer() {
        standalone_dryer::DryerSpec spec;
        spec.id = "dryer";
        spec.name = "Test dryer";
        spec.limits = {45.0f, 85.0f, 60, 2880};
        spec.zones = {{"a", "Chamber A"}};
        standalone_dryer::DryerControl control;
        control.start = [](const std::string&, float, int) { return AmsErrorHelper::success(); };
        control.stop = [](const std::string&) { return AmsErrorHelper::success(); };
        REQUIRE(standalone_dryer::StandaloneDryerRegistry::instance()
                    .add_dryer(kOwner, std::move(spec), std::move(control))
                    .empty());
        helix::ui::UpdateQueue::instance().drain();
    }

    static int visible() {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "ams_dryer_entry_visible");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }
};

} // namespace

TEST_CASE("dryer entry: wanted needs a dryer and no filament-system box", "[ams][dryer_entry]") {
    CHECK(ams_dryer_entry_wanted(true, false));
    CHECK_FALSE(ams_dryer_entry_wanted(false, false));
    CHECK_FALSE(ams_dryer_entry_wanted(true, true));
    CHECK_FALSE(ams_dryer_entry_wanted(false, true));
}

TEST_CASE_METHOD(XMLTestFixture, "dryer entry: a dryer beside a system with no zones shows it",
                 "[ams][dryer_entry]") {
    EntryRig rig;
    rig.install(std::make_unique<NoZoneMock>());
    CHECK(EntryRig::visible() == 0);

    EntryRig::add_dryer();
    CHECK(EntryRig::visible() == 1);
}

TEST_CASE_METHOD(XMLTestFixture, "dryer entry: no dryer, no entry", "[ams][dryer_entry]") {
    EntryRig rig;
    rig.install(std::make_unique<NoZoneMock>());
    EntryRig::add_dryer();
    REQUIRE(EntryRig::visible() == 1);

    standalone_dryer::StandaloneDryerRegistry::instance().remove_owner(kOwner);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(EntryRig::visible() == 0);
}

TEST_CASE_METHOD(XMLTestFixture, "dryer entry: a system with its own box shows no second entry",
                 "[ams][dryer_entry]") {
    EntryRig rig;
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    rig.install(std::move(backend));

    EntryRig::add_dryer();
    CHECK(EntryRig::visible() == 0);
}
