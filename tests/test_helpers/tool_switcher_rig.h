// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_backend_toolchanger.h"
#include "ams_feeder_control.h"
#include "ams_lane_faults.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "safety_settings_manager.h"
#include "src/ui/panel_widgets/tool_switcher_widget.h"
#include "tool_state.h"

#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace helix {

/// A responsive token as this run's breakpoint resolves it, so the boxes the
/// tool switcher tests build come from the same numbers the widget reads.
inline int resolve_px(const char* name, int fallback) {
    const char* s = lv_xml_get_const(nullptr, name);
    return s ? std::atoi(s) : fallback;
}

/// The tile size whose content box (the tile less space_md each side) is
/// content_w x content_h: the widget decides on the content box.
inline std::pair<int, int> tile_for_content(int content_w, int content_h) {
    const int inset = resolve_px("space_md", 10);
    return {content_w + 2 * inset, content_h + 2 * inset};
}

template <typename W> void resize_content(PanelWidgetHarness<W>& h, int content_w, int content_h) {
    const auto [w, hpx] = tile_for_content(content_w, content_h);
    h.resize(1, 1, w, hpx);
}

/// Backend double over the real AmsBackendToolChanger: its tool map is what
/// makes ToolState delegate to the backend instead of the Tn gcode fallback.
/// The swap and the park are recorded instead of sent, and answer straight from
/// a flag so a refusal has somewhere to travel FROM; the real backend's own
/// gates (not started, busy, printing) still run ahead of them. self_homes is
/// settable because it is the input that decides whether PAUSED is allowed.
class GateBackend : public helix::test::ToolChangerHelper, public ILaneFaults {
  public:
    explicit GateBackend(int slots) : ToolChangerHelper(slots) {
        feed_status("ready", 0);
    }

    void* capability(TypeTag tag) override {
        // Lane fault answers only while a case sets carriage_fault, as AFC gives them.
        if (tag == type_tag<ILaneFaults>() && carriage_fault.has_value())
            return static_cast<ILaneFaults*>(this);
        return ToolChangerHelper::capability(tag);
    }

    bool self_homes = false;
    bool tool_change_should_fail = false;
    int change_tool_calls = 0;
    int last_tool = -1;
    bool can_park = true;
    int park_calls = 0;
    /// What traits() answers for carriage_can_be_empty: false stands in for a
    /// shared toolhead, whose one head never leaves the carriage.
    bool heads_dock = true;
    /// Slot reads, which take the backend's mutex: what a widget refresh costs it.
    mutable int slot_info_calls = 0;

    /// The action get_system_info() reports in place of the backend's own; IDLE
    /// leaves the backend's.
    AmsAction report_action = AmsAction::IDLE;

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = ToolChangerHelper::get_system_info();
        if (report_action != AmsAction::IDLE) {
            info.action = report_action;
        }
        return info;
    }

    SlotInfo get_slot_info(int slot_index) const override {
        ++slot_info_calls;
        return ToolChangerHelper::get_slot_info(slot_index);
    }

    BackendTraits traits() const override {
        BackendTraits t = ToolChangerHelper::traits();
        t.filament_ops_self_home = self_homes;
        t.carriage_can_be_empty = t.carriage_can_be_empty && heads_dock;
        return t;
    }

    bool supports_tool_park() const override {
        return can_park;
    }

    /// What fault_concerns_carriage() answers; unset publishes no ILaneFaults.
    std::optional<bool> carriage_fault;
    bool fault_concerns_carriage() const override {
        return carriage_fault.value_or(true);
    }
    std::optional<ErrorEvent> current_error_with_cause(const std::string&) const override {
        return std::nullopt;
    }
    bool has_clearable_fault(int) const override {
        return false;
    }

    bool has_feeder = false;
    bool feeder_is_open = false;
    /// Every set_feeder_open() request, in order: true opens, false closes.
    std::vector<bool> feeder_requests;

    bool supports_feeder_control() const override {
        return has_feeder;
    }

    bool feeder_open() const override {
        return feeder_is_open;
    }

    AmsError set_feeder_open(bool open) override {
        feeder_requests.push_back(open);
        return AmsErrorHelper::success();
    }

  protected:
    AmsError do_change_tool(int tool_number) override {
        ++change_tool_calls;
        last_tool = tool_number;
        if (tool_change_should_fail) {
            return AmsError(AmsResult::TOOL_CHANGE_FAILED, "forced failure",
                            "Tool change did not complete", "Check the filament path and retry");
        }
        return AmsErrorHelper::success();
    }

    AmsError do_park_active_tool() override {
        ++park_calls;
        return AmsErrorHelper::success();
    }
};

/// A klipper-toolchanger printer with @p heads heads, each its own extruder,
/// driven through a GateBackend, with the warning and error toasts recorded.
/// Head 0 is mounted. "Confirm tool changes" is off, so a tap dispatches at
/// once; a test of the confirmation turns it on. Tears it all down on the way
/// out, so later test files inherit no tools, backend or setting.
struct ToolChangerRig {
    GateBackend* backend = nullptr;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    bool saved_confirm = SafetySettingsManager::instance().get_tool_change_require_confirmation();

    /// @p slots, where given, is the backend's lane count, for a rig whose
    /// lanes outnumber its heads.
    explicit ToolChangerRig(int heads, int slots = 0) {
        // Registered by name: the rail's repeat and its bindings read
        // tool_count and active_tool from XML.
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(true);
        PrinterDiscovery hw;
        nlohmann::json objects = nlohmann::json::array({"toolchanger", "heater_bed", "gcode_move"});
        for (int i = 0; i < heads; ++i) {
            objects.push_back("tool T" + std::to_string(i));
            objects.push_back(i == 0 ? std::string("extruder") : "extruder" + std::to_string(i));
        }
        hw.parse_objects(objects);
        ToolState::instance().init_tools(hw);
        REQUIRE(ToolState::instance().tool_count() == heads);
        // The changer's first status frame: T0 is on the carriage.
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});

        auto owned = std::make_unique<GateBackend>(slots > 0 ? slots : heads);
        backend = owned.get();
        AmsState::instance().deinit_subjects();
        AmsState::instance().init_subjects(true);
        AmsState::instance().set_backend(std::move(owned));
        load_heads();

        // The tile's tap callbacks, as the widget registry registers them before
        // any XML is built.
        register_tool_switcher_widget();

        ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings.push_back(msg); });
        ui::set_test_notification_error_hook(
            [this](const std::string& msg) { errors.push_back(msg); });
        SafetySettingsManager::instance().set_tool_change_require_confirmation(false);
    }

    ~ToolChangerRig() {
        SafetySettingsManager::instance().set_tool_change_require_confirmation(saved_confirm);
        ui::set_test_notification_warning_hook(nullptr);
        ui::set_test_notification_error_hook(nullptr);
        if (backend) {
            backend->stop();
        }
        AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Each tool holds a spool the user named: a dark PLA, a light PETG, then
    /// red ABS and teal PLA in turn.
    void load_heads() {
        static constexpr std::pair<uint32_t, const char*> kSpools[] = {
            {0x1A1A1A, "PLA"}, {0xF2F2F2, "PETG"}, {0xD62828, "ABS"}, {0x2A9D8F, "PLA"}};
        const int slots = backend->get_system_info().total_slots;
        for (int i = 0; i < slots; ++i) {
            SlotInfo info = backend->get_slot_info(i);
            const auto& spool = kSpools[static_cast<size_t>(i) % std::size(kSpools)];
            info.color_rgb = spool.first;
            info.material = spool.second;
            REQUIRE(helix::test::apply_edit(*backend, i, info).success());
        }
        backend->slot_info_calls = 0;
        ui::UpdateQueue::instance().drain();
    }

    ToolChangerRig(const ToolChangerRig&) = delete;
    ToolChangerRig& operator=(const ToolChangerRig&) = delete;

    /// Empty the carriage, as a toolchanger reports it.
    static void unmount() {
        ToolState::instance().update_from_status(
            nlohmann::json{{"toolchanger", {{"tool_number", -1}}}});
    }
};

} // namespace helix
