// SPDX-License-Identifier: GPL-3.0-or-later

// ACEPRO mock hardware (HELIX_MOCK_AMS=ace): the Kobra-S1/ACEPRO Klipper driver on
// one ACE Pro, publishing the manager `ace` (and its `ace_state` twin) beside the
// unit's `ace_instance_0` in the shape of the #1069 capture (fw V1.3.856), and
// answering the driver's commands with the notify deltas the reporter captured, so
// real discovery builds the production AmsBackendAce on its object path.

#include "moonraker_client_mock_ace.h"

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace helix;
using mock_internal::effective_mock_ams_env;
using mock_internal::gcode_param;

namespace {

/// The unit an ACE Pro is: four slots.
constexpr int kAceSlots = 4;
/// The unit's own temperature with the dryer off (the capture's ambient).
constexpr double kAceAmbientC = 34.0;
/// How fast the unit warms toward its dryer target, or cools back, per simulated second.
constexpr double kAceTempRateCPerS = 0.5;
/// One captured notify delta per tick of a tool change.
constexpr uint32_t kAceStepMs = 600;

/// An integer parameter of a command line, if present and numeric.
std::optional<int> int_param(const std::string& gcode, const char* key) {
    const auto text = gcode_param(gcode, key);
    if (!text) {
        return std::nullopt;
    }
    return helix::text_io::parse_leading<int>(*text);
}

} // namespace

bool MoonrakerClientMock::Impl::is_mock_ace() const {
    return effective_mock_ams_env() == "ace";
}

void MoonrakerClientMock::Impl::AceProUnit::init_ace() {
    std::lock_guard<std::mutex> lock(ace_mutex_);
    // Slots 0-2 are the capture's inventory; slot 3 is an empty bay as the driver
    // saves one (the #1098 saved_variables sample). Tool 0 is seated, and the
    // driver keeps feed assist on the slot it loaded.
    ace_slots_ = {{
        {"ready", {0, 230, 118}, "PLA", 225},
        {"ready", {255, 255, 255}, "PETG", 245},
        {"ready", {229, 57, 53}, "PETG", 255},
        {"empty", {0, 0, 0}, "", 0},
    }};
    ace_current_index_ = 0;
    ace_target_index_ = -1;
    ace_rdm_sensor_ = true;
    ace_toolhead_sensor_ = true;
    ace_feed_assist_slot_ = 0;
    ace_dryer_status_ = "stop";
    ace_dryer_target_ = 0;
    ace_dryer_duration_min_ = 0;
    ace_dryer_remain_s_ = 0.0;
    ace_unit_temp_ = kAceAmbientC;
    spdlog::info("[MoonrakerClientMock] ACE mock: ACEPRO driver, one ACE Pro, tool {} seated",
                 ace_current_index_);
}

nlohmann::json MoonrakerClientMock::Impl::AceProUnit::ace_manager_json_locked() const {
    return {
        {"ace_instances", 1},
        {"current_index", ace_current_index_},
        {"target_index", ace_target_index_},
        {"toolchange_in_progress", ace_target_index_ >= 0},
        {"endless_spool_enabled", false},
        {"endless_spool_match_mode", "exact"},
        {"ace_pro_enabled", true},
        {"toolhead_sensor", ace_toolhead_sensor_},
        {"rdm_sensor", ace_rdm_sensor_},
    };
}

nlohmann::json MoonrakerClientMock::Impl::AceProUnit::ace_instance_json_locked() const {
    nlohmann::json slots = nlohmann::json::array();
    for (int i = 0; i < kAceSlots; ++i) {
        const AceMockSlot& slot = ace_slots_[static_cast<size_t>(i)];
        slots.push_back({
            {"index", i},
            {"tool", i},
            {"status", slot.status},
            {"color", nlohmann::json::array({slot.color[0], slot.color[1], slot.color[2]})},
            {"material", slot.material},
            {"temp", slot.temp},
            {"rfid", false},
        });
    }
    return {
        {"status", "ready"},
        {"dryer_status",
         {{"status", ace_dryer_status_},
          {"target_temp", ace_dryer_target_},
          {"duration", ace_dryer_duration_min_},
          {"remain_time", static_cast<int>(ace_dryer_remain_s_)}}},
        {"temp", static_cast<int>(ace_unit_temp_)},
        {"enable_rfid", 1},
        {"fan_speed", ace_dryer_status_ == "stop" ? 0 : 7000},
        {"feed_assist_count", 0},
        {"cont_assist_time", 0.0},
        {"slots", slots},
        {"instance", 0},
        {"protocol", "ace1_json"},
        {"rfid_sync_enabled", true},
        {"feed_assist_slot", ace_feed_assist_slot_},
        {"model", "Anycubic Color Engine Pro"},
        {"firmware", "V1.3.856"},
        {"boot_firmware", "V1.0.1"},
        {"structure_version", "3"},
        {"usb_port", "/dev/ttyACM2"},
        {"usb_path", "1-1.3.4.3"},
        {"connection_state", "connected"},
    };
}

nlohmann::json MoonrakerClientMock::Impl::AceProUnit::ace_status_json() const {
    if (!owner_.is_mock_ace()) {
        return nlohmann::json::object();
    }
    std::lock_guard<std::mutex> lock(ace_mutex_);
    const nlohmann::json manager = ace_manager_json_locked();
    return {
        {"ace", manager}, {"ace_state", manager}, {"ace_instance_0", ace_instance_json_locked()}};
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::AceProUnit::gcode_ace(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t"));
    const bool change = cmd == "ACE_CHANGE_TOOL";
    const bool dry = cmd == "ACE_START_DRYING" || cmd == "ACE_STOP_DRYING";
    const bool assist = cmd == "ACE_ENABLE_FEED_ASSIST" || cmd == "ACE_DISABLE_FEED_ASSIST";
    const bool set_slot = cmd == "ACE_SET_SLOT";
    if (!change && !dry && !assist && !set_slot) {
        return std::nullopt;
    }
    const auto refuse = [this](const std::string& why) -> GcodeResult {
        spdlog::info("[MoonrakerClientMock] ACE mock refused: {}", why);
        owner_.dispatch_gcode_response("!! " + why);
        std::lock_guard<std::mutex> lock(owner_.gcode_error_mutex_);
        owner_.last_gcode_error_ = why;
        return 1;
    };
    // The driver acts on every unit when a dryer command names none; one unit is all
    // there is here, so only a wrong number is refused.
    if (const auto instance = int_param(gcode, "INSTANCE"); instance && *instance != 0) {
        return refuse("ACE instance " + std::to_string(*instance) + " not found");
    }

    if (dry) {
        {
            std::lock_guard<std::mutex> lock(ace_mutex_);
            if (cmd == "ACE_START_DRYING") {
                ace_dryer_status_ = "drying";
                ace_dryer_target_ = int_param(gcode, "TEMP").value_or(50);
                ace_dryer_duration_min_ = int_param(gcode, "DURATION").value_or(240);
                ace_dryer_remain_s_ = ace_dryer_duration_min_ * 60.0;
            } else {
                ace_dryer_status_ = "stop";
                ace_dryer_target_ = 0;
                ace_dryer_duration_min_ = 0;
                ace_dryer_remain_s_ = 0.0;
            }
        }
        owner_.dispatch_status_update(ace_status_json());
        return 0;
    }

    if (assist || set_slot) {
        const auto index = int_param(gcode, "INDEX");
        if (!index || *index < 0 || *index >= kAceSlots) {
            return refuse(cmd + ": INDEX must be 0-" + std::to_string(kAceSlots - 1));
        }
        {
            std::lock_guard<std::mutex> lock(ace_mutex_);
            if (assist) {
                ace_feed_assist_slot_ = cmd == "ACE_ENABLE_FEED_ASSIST" ? *index : -1;
            } else if (int_param(gcode, "EMPTY").value_or(0) == 1) {
                ace_slots_[static_cast<size_t>(*index)] = {"empty", {0, 0, 0}, "", 0};
            } else {
                AceMockSlot& slot = ace_slots_[static_cast<size_t>(*index)];
                slot.status = "ready";
                if (const auto material = gcode_param(gcode, "MATERIAL")) {
                    std::string m = *material;
                    m.erase(std::remove(m.begin(), m.end(), '"'), m.end());
                    slot.material = m;
                }
                slot.temp = int_param(gcode, "TEMP").value_or(slot.temp);
                if (const auto color = gcode_param(gcode, "COLOR")) {
                    size_t c = 0;
                    for (const std::string_view part : helix::text_io::lines(*color, ',')) {
                        if (c < slot.color.size()) {
                            slot.color[c++] = helix::text_io::parse_leading<int>(part).value_or(0);
                        }
                    }
                }
            }
        }
        owner_.dispatch_status_update(ace_status_json());
        return 0;
    }

    const auto tool = int_param(gcode, "TOOL");
    if (!tool || *tool < -1 || *tool >= kAceSlots) {
        return refuse("ACE_CHANGE_TOOL: TOOL must be -1-" + std::to_string(kAceSlots - 1));
    }
    int current = -1;
    bool empty_slot = false;
    {
        std::lock_guard<std::mutex> lock(ace_mutex_);
        current = ace_current_index_;
        empty_slot = *tool >= 0 && ace_slots_[static_cast<size_t>(*tool)].status == "empty";
    }
    if (empty_slot) {
        return refuse("ACE slot " + std::to_string(*tool) + " is empty");
    }
    if (*tool == current) {
        return 0;
    }

    // The captured notify deltas: a swap off a seated tool retracts it past the
    // hub (toolhead sensor, then the hub's rdm_sensor clears), then the new strand
    // makes the hub and the toolhead sensors before the driver seats it.
    std::vector<nlohmann::json> deltas;
    if (*tool >= 0) {
        deltas.push_back({{"current_index", current},
                          {"target_index", *tool},
                          {"toolchange_in_progress", true}});
    }
    if (current >= 0) {
        deltas.push_back({{"toolhead_sensor", false}});
        deltas.push_back({{"rdm_sensor", false}});
    }
    if (*tool >= 0) {
        deltas.push_back({{"rdm_sensor", true}});
        deltas.push_back({{"toolhead_sensor", true}});
        deltas.push_back(
            {{"current_index", *tool}, {"target_index", -1}, {"toolchange_in_progress", false}});
    } else {
        deltas.push_back({{"current_index", -1}});
    }

    const auto apply = [this](const nlohmann::json& delta) {
        nlohmann::json frame = {{"ace", delta}, {"ace_state", delta}};
        {
            std::lock_guard<std::mutex> lock(ace_mutex_);
            if (delta.contains("current_index")) {
                ace_current_index_ = delta["current_index"].get<int>();
                // The driver turns feed assist on at the end of a load and off with
                // nothing loaded.
                ace_feed_assist_slot_ = ace_current_index_;
                frame["ace_instance_0"] = {{"feed_assist_slot", ace_feed_assist_slot_}};
            }
            if (delta.contains("target_index")) {
                ace_target_index_ = delta["target_index"].get<int>();
            }
            if (delta.contains("rdm_sensor")) {
                ace_rdm_sensor_ = delta["rdm_sensor"].get<bool>();
            }
            if (delta.contains("toolhead_sensor")) {
                ace_toolhead_sensor_ = delta["toolhead_sensor"].get<bool>();
            }
        }
        owner_.dispatch_status_update(frame);
    };
    const nlohmann::json last = deltas.back();
    deltas.pop_back();
    std::vector<helix::SharedCallback<void()>> steps;
    for (const auto& delta : deltas) {
        steps.emplace_back([apply, delta] { apply(delta); });
    }
    const int target = *tool;
    owner_.play_console_steps(std::move(steps), kAceStepMs, [apply, last, target] {
        apply(last);
        spdlog::info("[MoonrakerClientMock] ACE mock: tool {} seated", target);
    });
    return 0;
}

void MoonrakerClientMock::Impl::AceProUnit::service_ace_dryer(double dt_s) {
    bool publish = false;
    {
        std::lock_guard<std::mutex> lock(ace_mutex_);
        const bool drying = ace_dryer_status_ != "stop";
        const int minutes_before = static_cast<int>(ace_dryer_remain_s_) / 60;
        const int temp_before = static_cast<int>(ace_unit_temp_);
        if (drying) {
            ace_dryer_remain_s_ = std::max(0.0, ace_dryer_remain_s_ - dt_s);
            if (ace_dryer_remain_s_ <= 0.0) {
                ace_dryer_status_ = "stop";
                ace_dryer_target_ = 0;
                ace_dryer_duration_min_ = 0;
                publish = true;
            }
        }
        const double goal = drying ? static_cast<double>(ace_dryer_target_) : kAceAmbientC;
        const double step = kAceTempRateCPerS * dt_s;
        ace_unit_temp_ = ace_unit_temp_ < goal ? std::min(goal, ace_unit_temp_ + step)
                                               : std::max(goal, ace_unit_temp_ - step);
        publish = publish || static_cast<int>(ace_dryer_remain_s_) / 60 != minutes_before ||
                  static_cast<int>(ace_unit_temp_) != temp_before;
    }
    if (publish) {
        // Built under the lock, dispatched outside it: the notify callback may
        // read the mock back.
        nlohmann::json frame;
        {
            std::lock_guard<std::mutex> lock(ace_mutex_);
            const nlohmann::json instance = ace_instance_json_locked();
            frame = {{"ace_instance_0",
                      {{"dryer_status", instance["dryer_status"]},
                       {"temp", instance["temp"]},
                       {"fan_speed", instance["fan_speed"]}}}};
        }
        owner_.dispatch_status_update(frame);
    }
}

void MoonrakerClientMock::Impl::init_ace() {
    ace_->init_ace();
}

void MoonrakerClientMock::Impl::service_ace_dryer(double dt_s) {
    ace_->service_ace_dryer(dt_s);
}

nlohmann::json MoonrakerClientMock::Impl::ace_status_json() const {
    return ace_->ace_status_json();
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_ace(const std::string& gcode) {
    return ace_->gcode_ace(gcode);
}
