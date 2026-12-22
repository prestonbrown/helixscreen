// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// "Effective auto match" is the toggle-aware rule FilamentMapper resolves lane colors with. A
// backend that can honor a tool->lane pick, by a mapping card or a pre-print send, follows the
// user's setting. One that can by neither route (ACE) has no picker to flip it, so it always
// auto-matches. A pre-print-send backend is held at auto-match while
// helix::kPreprintSeedFollowsUserSetting is false.

#include "ui_print_select_detail_view.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_harness.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "settings_manager.h"

#include <memory>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Installs an AMS backend of a chosen remap shape and restores both process singletons it
/// touches: AmsState's backend and the persisted auto-color setting.
struct AutoMatchFixture : public LVGLTestFixture {
    AutoMatchFixture() {
        // Without this set_auto_color_map() does not stick: it writes an lv_subject.
        helix::SettingsManager::instance().init_subjects();
        prev_auto_color_ = helix::SettingsManager::instance().get_auto_color_map();

        AmsState::instance().init_subjects(true);
    }

    ~AutoMatchFixture() override {
        AmsState::instance().set_backend(nullptr);
        helix::SettingsManager::instance().set_auto_color_map(prev_auto_color_);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// The three shapes the rule has to tell apart: the mock for two of them and
    /// the real U1 backend for the third, so no case here is a re-implementation
    /// of the predicate.
    enum class Shape {
        Persistent,   ///< AFC / CFS / Happy Hare / QIDI: Native, writes a table
        PreprintOnly, ///< Snapmaker U1: PrePrintSend + requires_preprint_send()
        NeitherRoute, ///< ACE: RemapStrategy::None — no picker exists
    };

    /// The mock answers Persistent by default and NeitherRoute when told to.
    static std::unique_ptr<AmsBackend> make_mock(Shape shape) {
        auto mock = std::make_unique<AmsBackendMock>(4);
        if (shape == Shape::NeitherRoute) {
            // Declared explicitly rather than borrowed from tool-changer mode,
            // which declares Native, as AmsBackendToolChanger does.
            mock->set_remap_strategy(AmsBackend::RemapStrategy::None);
        }
        return mock;
    }

    static AmsBackend* install_backend(Shape shape) {
        std::unique_ptr<AmsBackend> backend;
        if (shape == Shape::PreprintOnly) {
            backend = std::make_unique<helix::test::WiredBackend<AmsBackendSnapmaker>>();
        } else {
            backend = make_mock(shape);
        }
        auto* raw = backend.get();
        AmsState::instance().set_backend(std::move(backend));

        // A backend that stopped modeling its shape would leave one branch untested.
        switch (shape) {
        case Shape::Persistent:
            REQUIRE(helix::printer::can_remap(*raw));
            REQUIRE(helix::printer::remap_is_persistent(raw->get_remap_strategy()));
            break;
        case Shape::PreprintOnly:
            REQUIRE(helix::printer::can_remap(*raw));
            REQUIRE_FALSE(helix::printer::remap_is_persistent(raw->get_remap_strategy()));
            REQUIRE(raw->requires_preprint_send());
            break;
        case Shape::NeitherRoute:
            REQUIRE_FALSE(helix::printer::can_remap(*raw));
            REQUIRE_FALSE(raw->requires_preprint_send());
            break;
        }
        REQUIRE(AmsState::instance().get_backend() == raw);
        return raw;
    }

    static void set_auto_color_map(bool on) {
        helix::SettingsManager::instance().set_auto_color_map(on);
        REQUIRE(helix::SettingsManager::instance().get_auto_color_map() == on);
    }

    bool prev_auto_color_ = false;
};

} // namespace

TEST_CASE_METHOD(AutoMatchFixture,
                 "PrintSelectDetailView::effective_auto_match follows the backend and the setting",
                 "[auto_match][print_select][detail_view][ams][snapmaker]") {
    static_assert(!helix::kPreprintSeedFollowsUserSetting,
                  "kPreprintSeedFollowsUserSetting flipped: a pre-print backend now follows the "
                  "persisted setting, so invert its rows.");
    struct Row {
        const char* name;
        std::optional<Shape> backend; ///< none = no AMS
        bool setting;
        bool matches;
    };
    const Row rows[] = {
        {"neither route, setting off", Shape::NeitherRoute, false, true},
        {"neither route, setting on", Shape::NeitherRoute, true, true},
        {"table-writing, setting off", Shape::Persistent, false, false},
        {"table-writing, setting on", Shape::Persistent, true, true},
        {"pre-print send held, setting off", Shape::PreprintOnly, false, true},
        {"no backend", std::nullopt, false, true},
    };
    helix::ui::PrintSelectDetailView view;
    for (const Row& row : rows) {
        INFO(row.name);
        if (row.backend) {
            install_backend(*row.backend);
        } else {
            AmsState::instance().set_backend(nullptr);
        }
        set_auto_color_map(row.setting);
        CHECK(view.effective_auto_match() == row.matches);
    }
}

TEST_CASE_METHOD(AutoMatchFixture,
                 "AmsState::seed_tool_mappings uses the effective rule or the caller's toggle",
                 "[ams][auto_match][seed]") {
    // Colors chosen so positional and color-matched answers differ.
    const std::vector<helix::GcodeToolInfo> tools = {{0, 0xFF0000, "PLA"}, {1, 0x0000FF, "PLA"}};
    const std::vector<helix::AvailableSlot> slots = {
        {0, 0, 0x0000FF, "PLA", false, -1}, // blue
        {1, 0, 0xFF0000, "PLA", false, -1}, // red
    };
    const auto mapped = [](const auto& seeded) {
        std::vector<int> out;
        for (const auto& m : seeded) {
            out.push_back(m.mapped_slot);
        }
        return out;
    };
    auto& ams = AmsState::instance();

    // The pinned backend matches by color although the stored setting says no.
    install_backend(Shape::PreprintOnly);
    set_auto_color_map(false);
    REQUIRE(ams.effective_auto_match());
    CHECK(mapped(ams.seed_tool_mappings(tools, slots)) == std::vector<int>{1, 0});

    // The mapping modal supplies its own live toggle rather than the persisted one.
    install_backend(Shape::Persistent);
    set_auto_color_map(true);
    CHECK(mapped(ams.seed_tool_mappings(tools, slots, true)) == std::vector<int>{1, 0});
    CHECK(mapped(ams.seed_tool_mappings(tools, slots, false)) == std::vector<int>{0, 1});
}
