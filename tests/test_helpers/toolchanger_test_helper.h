// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "helix_shared_callback.h"

// Real backend with gcode captured. client_ is null, so ensure_homed_then()
// routes straight to execute_gcode().

#include "ams_backend_toolchanger.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "json_fwd.h"
#include "moonraker_error.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace helix::test {

using json = nlohmann::json;

/// A tool-changer backend of type @p Base with its gcode captured instead of
/// sent. The ack callback never runs, so a dispatched swap stays in flight.
template <typename Base> class GcodeCaptureBackend : public Base {
  public:
    template <typename... Args>
    explicit GcodeCaptureBackend(Args&&... args)
        : Base(nullptr, nullptr, std::forward<Args>(args)...) {
        this->running_ = true;
    }

    ~GcodeCaptureBackend() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    AmsError execute_gcode(const std::string& gcode) override {
        sent_.push_back(gcode);
        if (fail_gcode_) {
            return AmsErrorHelper::command_failed(gcode, "simulated send failure");
        }
        return AmsErrorHelper::success();
    }

    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        sent_.push_back(gcode);
        acks_.push_back(std::move(on_complete));
        if (fail_gcode_) {
            return AmsErrorHelper::command_failed(gcode, "simulated send failure");
        }
        return AmsErrorHelper::success();
    }

    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool silent) override {
        sent_.push_back(gcode);
        acks_.push_back(std::move(on_complete));
        (void)silent;
        if (on_error) {
            on_errors_.push_back(std::move(on_error));
        }
        if (fail_gcode_) {
            return AmsErrorHelper::command_failed(gcode, "simulated send failure");
        }
        return AmsErrorHelper::success();
    }

    /// Answer the last send that asked for an error callback with Klipper's
    /// rejection, then run what the backend queued for the main thread.
    void reject_last_send(MoonrakerErrorType type, const std::string& message) {
        if (!on_errors_.empty()) {
            reject_send(on_errors_.size() - 1, type, message);
        }
    }

    /// The same for the Nth such send (0-based).
    void reject_send(size_t index, MoonrakerErrorType type, const std::string& message) {
        const auto on_error = std::exchange(on_errors_.at(index), nullptr);
        if (!on_error) {
            return;
        }
        MoonrakerError err;
        err.type = type;
        err.message = message;
        on_error(err);
        // The dispatch and then the job each hand the answer to the main thread.
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Answer the Nth completion-callback send (0-based) as the macro finishing,
    /// then run what the backend queued for the main thread.
    void ack(size_t index) {
        if (index >= acks_.size() || !acks_[index]) {
            return;
        }
        acks_[index]();
        helix::ui::UpdateQueue::instance().drain();
    }
    void ack_last() {
        ack(acks_.size() - 1);
    }
    [[nodiscard]] size_t ack_count() const {
        return acks_.size();
    }

    /// Make every subsequent execute_gcode() fail, to exercise the error legs.
    void set_fail_gcode(bool fail) {
        fail_gcode_ = fail;
    }

    void feed(const json& status) {
        this->handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }

    [[nodiscard]] const std::vector<std::string>& sent() const {
        return sent_;
    }

    /// Every gcode any execute_gcode virtual sent. Public, and shared with
    /// every derived fixture: a redeclared copy in a subclass silently
    /// collects only the overloads that subclass overrides, and the tests
    /// read an empty history of everything else.
    std::vector<std::string> sent_;
    bool fail_gcode_ = false;
    std::vector<helix::SharedCallback<void()>> acks_;
    std::vector<helix::SharedCallback<void(const MoonrakerError&)>> on_errors_;
};

class ToolChangerHelper : public GcodeCaptureBackend<AmsBackendToolChanger> {
  private:
    bool homed_ = true;
    std::map<int, HeadHeat> heat_;

    [[nodiscard]] std::optional<HeadHeat> head_heat(int head) const override {
        const auto it = heat_.find(head);
        return it == heat_.end() ? std::nullopt : std::make_optional(it->second);
    }

  public:
    explicit ToolChangerHelper(int tool_count) {
        std::vector<std::string> names;
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
    }

    /// What toolhead_homed() answers; a load dispatched while false starts with
    /// a homing step.
    void set_homed(bool homed) {
        homed_ = homed;
    }
    /// A head's heater as the printer reports it, then the frame that carries it
    /// to the backend.
    void set_head_heat(int head, float temperature, float target) {
        heat_[head] = HeadHeat{temperature, target};
        feed(json{{"extruder", {{"temperature", temperature}}}});
        helix::ui::UpdateQueue::instance().drain();
    }
    [[nodiscard]] bool toolhead_homed() const override {
        return homed_;
    }

    void feed_status(const char* status, int tool_number) {
        feed(json{{"toolchanger", {{"status", status}, {"tool_number", tool_number}}}});
    }
};

} // namespace helix::test
