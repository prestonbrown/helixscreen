// SPDX-License-Identifier: GPL-3.0-or-later

#include "companion_status_publisher.h"

#include "app_globals.h"
#include "connection_state.h"
#include "core/observer_factory.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "print_start_phase.h"
#include "printer_network_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "vendor_state_push.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

#include "hv/json.hpp"

namespace helix {

using json = nlohmann::json;

namespace {

constexpr uint32_t kTimerPeriodMs = 1000;

json positive_or_null(int value) {
    return value > 0 ? json(value) : json(nullptr);
}

CompanionStatusInputs read_inputs() {
    auto& ps = get_printer_state();
    CompanionStatusInputs in;
    if (!ps.are_subjects_initialized()) {
        return in;
    }
    auto& print = ps.print_state();
    in.phase = lv_subject_get_int(print.get_print_start_phase_subject());
    in.phase_progress = lv_subject_get_int(print.get_print_start_progress_subject());
    in.phase_message = lv_subject_get_string(print.get_print_start_message_subject());
    in.preprint_remaining_s = lv_subject_get_int(print.get_preprint_remaining_subject());
    in.progress = lv_subject_get_int(print.get_print_progress_display_subject());
    in.time_left_s = lv_subject_get_int(print.get_print_time_left_subject());
    in.layer = lv_subject_get_int(print.get_print_layer_current_subject());
    in.layers = lv_subject_get_int(print.get_print_layer_total_subject());
    in.active = lv_subject_get_int(print.get_print_active_subject()) != 0 ||
                in.phase != static_cast<int>(PrintStartPhase::IDLE);
    return in;
}

} // namespace

json companion_status_message(const CompanionStatusInputs& in) {
    const auto phase = static_cast<PrintStartPhase>(in.phase);
    const bool idle = phase == PrintStartPhase::IDLE;
    const json layers = positive_or_null(in.layers);
    return json{
        {"version", kCompanionStatusVersion},
        {"phase", idle ? json(nullptr) : json(std::string(print_start_phase_name(phase)))},
        {"phase_progress", std::clamp(in.phase_progress, 0, 100)},
        {"phase_message", in.phase_message},
        {"preprint_remaining_s", positive_or_null(in.preprint_remaining_s)},
        {"progress", std::clamp(in.progress, 0, 100)},
        {"eta_s", positive_or_null(in.time_left_s)},
        {"layer", layers.is_null() ? json(nullptr) : json(in.layer)},
        {"layers", layers},
    };
}

bool companion_status_may_send(PluginFeatureState feature, bool connected) {
    return connected && feature == PluginFeatureState::Ready;
}

bool CompanionStatusPacer::due(uint32_t now_ms, bool changed, bool active) const {
    if (!last_sent_ms_) {
        return true;
    }
    const uint32_t since = now_ms - *last_sent_ms_;
    if (changed && since >= kCompanionMinIntervalMs) {
        return true;
    }
    return active && since >= kCompanionKeepaliveMs;
}

void CompanionStatusPacer::sent(uint32_t now_ms) {
    last_sent_ms_ = now_ms;
}

void CompanionStatusPacer::reset() {
    last_sent_ms_.reset();
}

CompanionStatusPublisher::CompanionStatusPublisher(IMoonrakerAPI* api, InputsSource inputs,
                                                   FeatureSource feature, Sender sender)
    : api_(api), inputs_(inputs ? std::move(inputs) : InputsSource(read_inputs)),
      feature_(feature ? std::move(feature) : FeatureSource([this] {
          return CompanionFeatureProbe{
              current_plugin_feature(kCompanionStatusFeature, kCompanionStatusMinVersion)};
      })),
      sender_(std::move(sender)) {
    if (!sender_) {
        sender_ = [this](const json& status, std::function<void()> on_failure) {
            if (api_ == nullptr) {
                return;
            }
            api_->get_client().send_jsonrpc(
                kCompanionStatusMethod, json{{"status", status}}, [](const json&) {},
                [on_failure](const MoonrakerError& err) {
                    spdlog::debug("[CompanionStatusPublisher] Send failed: {}", err.message);
                    on_failure();
                },
                0, /*silent=*/true);
        };
    }
}

CompanionStatusPublisher::~CompanionStatusPublisher() = default;

void CompanionStatusPublisher::start() {
    auto& ps = get_printer_state();
    auto& print = ps.print_state();
    const auto& life = ps.get_subjects_lifetime();
    const auto changed = [](CompanionStatusPublisher* self, int) { self->on_subject_changed(); };
    for (lv_subject_t* subject :
         {print.get_print_start_phase_subject(), print.get_print_start_progress_subject(),
          print.get_preprint_remaining_subject(), print.get_print_progress_display_subject(),
          print.get_print_time_left_subject(), print.get_print_layer_current_subject(),
          print.get_print_layer_total_subject(), print.get_print_active_subject(),
          ps.plugin_status_state().get_helix_plugin_probe_seq_subject()}) {
        observers_.push_back(ui::observe<int>(subject, this, changed, life));
    }
    observers_.push_back(ui::observe<const char*>(
        print.get_print_start_message_subject(), this,
        [](CompanionStatusPublisher* self, const char*) { self->on_subject_changed(); }, life));
    observers_.push_back(ui::observe<int>(
        ps.network_state().get_printer_connection_state_subject(), this,
        [](CompanionStatusPublisher* self, int state) {
            self->on_connection_state(static_cast<ConnectionState>(state));
            self->evaluate(lv_tick_get());
        },
        life));
    // A change the interval held back, and the keepalive, wait on this.
    if (lv_is_initialized()) {
        timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                static_cast<CompanionStatusPublisher*>(lv_timer_get_user_data(timer))
                    ->evaluate(lv_tick_get());
            },
            kTimerPeriodMs, this));
    }
}

void CompanionStatusPublisher::on_connection_state(ConnectionState state) {
    const bool connected = state == ConnectionState::CONNECTED;
    if (connected == connected_) {
        return;
    }
    if (!connected) {
        // A probe seen so far belongs to the connection that just ended. The client's
        // own connection counter misses an automatic reconnect, so this one counts every
        // disconnect seen here; a probe may arrive before or after CONNECTED is delivered.
        ++connection_epoch_;
    }
    connected_ = connected;
    // The plugin on a new connection holds no copy of this one's status.
    last_sent_.clear();
    pacer_.reset();
}

void CompanionStatusPublisher::on_subject_changed() {
    evaluate(lv_tick_get());
}

void CompanionStatusPublisher::evaluate(uint32_t now_ms) {
    const CompanionFeatureProbe feature = feature_();
    // True on becoming usable and on each later probe: the plugin may have
    // restarted and holds nothing of ours.
    const bool resend =
        feature_tracker_.update(feature.probe.state, feature.probe.seq, connection_epoch_);
    if (!companion_status_may_send(feature.probe.state, connected_) ||
        !feature_tracker_.pushing()) {
        return;
    }
    if (resend) {
        last_sent_.clear();
        pacer_.reset();
    }
    const CompanionStatusInputs inputs = inputs_();
    const json status = companion_status_message(inputs);
    // The phase message comes from a fixed buffer that can end mid-character.
    std::string serialized = json_util::safe_dump(status);
    if (!pacer_.due(now_ms, serialized != last_sent_, inputs.active)) {
        return;
    }
    pacer_.sent(now_ms);
    last_sent_ = std::move(serialized);
    spdlog::debug("[CompanionStatusPublisher] Sending {}", last_sent_);
    sender_(status, [this, token = lifetime_.token()] {
        // The next evaluation sends it again.
        token.defer("CompanionStatusPublisher::send_failed", [this] { last_sent_.clear(); });
    });
}

} // namespace helix
