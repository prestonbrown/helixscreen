// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"
#include "sensor_manager.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

/// Web Setup's devices (docs/devel/plans/2026-12-01-web-setup-phase3-design.md, "Slice 5a"):
/// the fans' names and the sensors' roles and switches, as Settings > Devices > Fans and
/// Sensors show them, changed through the functions those pages run.
namespace helix::web_setup {

/// The most characters a fan name may have, and the most changes one POST may carry.
inline constexpr size_t kMaxFanNameChars = 48;
inline constexpr size_t kMaxDeviceChanges = 64;

/**
 * @brief The devices routes, run on the UI thread (same handoff as the other routes).
 *
 * All or nothing: every change of a POST is checked (a fan or sensor this printer has, a
 * name the screen could show, a role the row offers, a switch the row has) before any
 * runs. One-deep revert, for the printer it was made on.
 */
class DevicesEndpoint {
  public:
    struct Fan {
        std::string object;
        std::string name;
        std::string type; ///< translated
        bool controllable = false;
    };
    struct Env {
        std::function<std::optional<std::string>(const std::string& stem)> read_xml;
        std::function<std::string(const std::string&)> translate;
        std::function<std::vector<Fan>()> fans;
        std::function<std::string(const std::string& object)> fan_custom_name;
        std::function<void(const std::string& object, const std::string& name)> rename_fan;
        /// The managers with a Settings > Sensors section.
        std::function<std::vector<sensors::SensorManager*>()> sensor_managers;
        std::function<bool()> monitoring;
        std::function<void(bool)> set_monitoring;
        std::function<bool()> door_check;
        std::function<void(bool)> set_door_check;
        std::function<std::string()> printer_id;
    };

    explicit DevicesEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return revert_.has_value();
    }
    /// Drops the pending revert: the server stopped, the printer changed, or every paired
    /// browser was forgotten.
    void forget_revert() {
        revert_.reset();
    }

  private:
    SetupReply get() const;
    SetupReply apply(const std::string& body);
    SetupReply revert();

    struct SensorBefore {
        sensors::SensorManager* manager = nullptr;
        uint8_t role = 0;
        sensors::RowToggle toggle = sensors::RowToggle::None;
        bool toggle_value = false;
        /// As the POST left it: a revert touches the row only while it still is.
        uint8_t role_after = 0;
        bool toggle_after = false;
    };
    struct Revert {
        std::string printer;
        std::map<std::string, std::string> fan_names;       ///< object -> custom name before
        std::map<std::string, std::string> fan_names_after; ///< object -> as the POST left it
        std::map<std::string, SensorBefore> sensors;        ///< klipper name -> as it was
        std::optional<bool> monitoring;
        std::optional<bool> door_check;
        std::optional<bool> monitoring_after;
        std::optional<bool> door_check_after;
    };

    Env env_;
    std::optional<Revert> revert_;
};

/// The endpoint's Env in the app: PrinterFanState, the sensor managers and the Devices
/// pages' functions.
DevicesEndpoint::Env app_devices_env();

} // namespace helix::web_setup
