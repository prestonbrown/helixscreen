// SPDX-License-Identifier: GPL-3.0-or-later

#include "buffer_status_modal.h"

#include "ui_callback_helpers.h"
#include "ui_clog_bar.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "buffer_reading.h"
#include "clog_meter_geometry.h"
#include "core/observer_factory.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <memory>

namespace {
// Bound only by the modal's XML and written only by populate(), so the subjects
// stay up across a printer switch; the next instance reads them where they are.
helix::WidgetSubjects s_subjects{"BufferStatusModalSubjects",
                                 StaticSubjectRegistry::Lifetime::Process};
} // namespace

// Static member definitions
helix::Subject BufferStatusModal::type_subject_;
helix::Subject BufferStatusModal::show_meter_subject_;
helix::Subject BufferStatusModal::show_espooler_subject_;
helix::Subject BufferStatusModal::show_flow_subject_;
helix::Subject BufferStatusModal::show_distance_subject_;
helix::Subject BufferStatusModal::description_subject_;
helix::Subject BufferStatusModal::unsupported_subject_;
char BufferStatusModal::unsupported_buf_[128];
char BufferStatusModal::description_buf_[128]{};
helix::Subject BufferStatusModal::show_reading_subject_;
helix::Subject BufferStatusModal::status_subject_;
helix::Subject BufferStatusModal::value_subject_;
char BufferStatusModal::value_buf_[64]{};
helix::Subject BufferStatusModal::target_subject_;
char BufferStatusModal::target_buf_[48]{};
helix::Subject BufferStatusModal::trace_caption_subject_;
char BufferStatusModal::trace_caption_buf_[64]{};
helix::Subject BufferStatusModal::espooler_value_subject_;
char BufferStatusModal::espooler_buf_[128]{};
helix::Subject BufferStatusModal::gear_sync_value_subject_;
char BufferStatusModal::gear_sync_buf_[32]{};
helix::Subject BufferStatusModal::flow_value_subject_;
char BufferStatusModal::flow_buf_[32]{};
helix::Subject BufferStatusModal::flow_help_available_subject_;
helix::Subject BufferStatusModal::flow_help_open_subject_;
helix::Subject BufferStatusModal::show_feedback_subject_;
helix::Subject BufferStatusModal::feedback_value_subject_;
char BufferStatusModal::feedback_buf_[32]{};
helix::Subject BufferStatusModal::state_subject_;
char BufferStatusModal::state_buf_[128]{};
helix::Subject BufferStatusModal::fault_distance_subject_;
char BufferStatusModal::fault_distance_buf_[128]{};

BufferStatusModal::BufferStatusModal() {
    // Before show() parses the XML.
    register_xml_callbacks({{"on_buffer_flow_info_clicked", on_flow_info_clicked}});
    init_subjects();
}

void BufferStatusModal::on_flow_info_clicked(lv_event_t* /*e*/) {
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    // The flow row's (i) swaps the trace for what the flow figure means.
    lv_subject_set_int(&flow_help_open_subject_,
                       lv_subject_get_int(&flow_help_open_subject_) ? 0 : 1);
#endif
}

BufferStatusModal::~BufferStatusModal() {
    // Both go before Modal::~Modal() destroys the dialog tree, so each can
    // remove its callbacks from widgets that still exist.
    slider_.reset();
    clog_bar_.reset();
}

void BufferStatusModal::init_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_INT(type_subject_, 0, "buf_type", s_subjects);
        UI_MANAGED_SUBJECT_INT(show_meter_subject_, 0, "buf_show_meter", s_subjects);
        UI_MANAGED_SUBJECT_INT(show_espooler_subject_, 0, "buf_show_espooler", s_subjects);
        UI_MANAGED_SUBJECT_INT(show_flow_subject_, 0, "buf_show_flow", s_subjects);
        UI_MANAGED_SUBJECT_INT(show_distance_subject_, 0, "buf_show_distance", s_subjects);
        UI_MANAGED_SUBJECT_STRING(description_subject_, description_buf_, "", "buf_description",
                                  s_subjects);
        UI_MANAGED_SUBJECT_INT(show_reading_subject_, 0, "buf_show_reading", s_subjects);
        UI_MANAGED_SUBJECT_INT(status_subject_, 0, "buf_status", s_subjects);
        UI_MANAGED_SUBJECT_STRING(value_subject_, value_buf_, "", "buf_value", s_subjects);
        UI_MANAGED_SUBJECT_STRING(target_subject_, target_buf_, "", "buf_target", s_subjects);
        UI_MANAGED_SUBJECT_STRING(trace_caption_subject_, trace_caption_buf_, "",
                                  "buf_trace_caption", s_subjects);
        UI_MANAGED_SUBJECT_STRING(unsupported_subject_, unsupported_buf_, "", "buf_unsupported",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(espooler_value_subject_, espooler_buf_, "", "buf_espooler_value",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(gear_sync_value_subject_, gear_sync_buf_, "",
                                  "buf_gear_sync_value", s_subjects);
        UI_MANAGED_SUBJECT_STRING(flow_value_subject_, flow_buf_, "", "buf_flow_value", s_subjects);
        UI_MANAGED_SUBJECT_INT(flow_help_available_subject_, 0, "buf_flow_help_available",
                               s_subjects);
        UI_MANAGED_SUBJECT_INT(flow_help_open_subject_, 0, "buf_flow_help_open", s_subjects);
        UI_MANAGED_SUBJECT_INT(show_feedback_subject_, 0, "buf_show_feedback", s_subjects);
        UI_MANAGED_SUBJECT_STRING(feedback_value_subject_, feedback_buf_, "", "buf_feedback_value",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(state_subject_, state_buf_, "", "buf_state", s_subjects);
        UI_MANAGED_SUBJECT_STRING(fault_distance_subject_, fault_distance_buf_, "",
                                  "buf_fault_distance", s_subjects);
    });
}

helix::BufferReading BufferStatusModal::populate(const helix::AmsSystemInfo& info,
                                                 int effective_unit) {
    // Cleared up front: the modal's subjects are static, so a message left from
    // a previous open would otherwise sit under a supported backend's body.
    lv_subject_set_string(&unsupported_subject_, "");

    // The slider and its words follow this unit's buffer, or with -1 the one
    // feeding the toolhead.
    const helix::BufferReading r = helix::buffer_reading(info, effective_unit);
    lv_subject_set_int(&show_meter_subject_, r.has_slider ? 1 : 0);
    lv_subject_set_int(&show_reading_subject_, r.present() ? 1 : 0);
    lv_subject_set_int(&status_subject_, static_cast<int>(r.status));
    lv_subject_set_string(&description_subject_, helix::buffer_lean_text(r));
    const std::string value =
        (r.has_slider && !r.text_only())
            ? fmt::format("{} {}", helix::buffer_label(r), helix::buffer_value_text(r))
            : helix::buffer_value_text(r);
    lv_subject_set_string(&value_subject_, value.c_str());
    lv_subject_set_string(&target_subject_, helix::buffer_target_text(r).c_str());
    lv_subject_set_string(&trace_caption_subject_, helix::buffer_trace_caption(r));

    switch (helix::ams_type_traits(info.type).buffer_rows) {
    case helix::AmsBufferRows::SyncDrive: {
        lv_subject_set_int(&type_subject_, 1);

        switch (info.spool_motor) {
        case helix::SpoolMotorAction::None:
            lv_subject_set_int(&show_espooler_subject_, 0);
            break;
        case helix::SpoolMotorAction::Rewinding:
            lv_subject_set_int(&show_espooler_subject_, 1);
            lv_subject_set_string(&espooler_value_subject_, lv_tr("Rewinding"));
            break;
        case helix::SpoolMotorAction::Assisting:
            lv_subject_set_int(&show_espooler_subject_, 1);
            lv_subject_set_string(&espooler_value_subject_, lv_tr("Assisting"));
            break;
        case helix::SpoolMotorAction::Other:
            lv_subject_set_int(&show_espooler_subject_, 1);
            lv_subject_set_string(&espooler_value_subject_, info.espooler_state.c_str());
            break;
        }

        lv_subject_set_string(&gear_sync_value_subject_,
                              info.sync_drive ? lv_tr("Active") : lv_tr("Inactive"));

        const char* feedback = helix::buffer_feedback_text(info.buffer_feedback);
        lv_subject_set_string(&feedback_value_subject_, feedback);
        lv_subject_set_int(&show_feedback_subject_, feedback[0] != '\0' ? 1 : 0);

        bool sync_flow = false;
        if (info.sync_feedback_flow_rate >= 0) {
            auto flow_str = fmt::format("{:.0f}%", info.sync_feedback_flow_rate);
            lv_subject_set_string(&flow_value_subject_, flow_str.c_str());
            lv_subject_set_int(&show_flow_subject_, 1);
            sync_flow = true;
        } else if (info.encoder_flow_rate >= 0) {
            auto flow_str = fmt::format("{}%", info.encoder_flow_rate);
            lv_subject_set_string(&flow_value_subject_, flow_str.c_str());
            lv_subject_set_int(&show_flow_subject_, 1);
        } else {
            lv_subject_set_int(&show_flow_subject_, 0);
        }
#if HELIX_HAS_AMS_DEVICE_EXTRAS
        lv_subject_set_int(&flow_help_available_subject_, sync_flow ? 1 : 0);
#endif
        if (!sync_flow) {
            lv_subject_set_int(&flow_help_open_subject_, 0);
        }
        break;
    }
    case helix::AmsBufferRows::UnitBuffer: {
        lv_subject_set_int(&type_subject_, 2);

        // These rows describe one unit's buffer: the one asked for, else the
        // one the reading came from.
        const int unit_index = helix::buffer_view_unit(info, effective_unit);
        bool found_health = false;
        if (unit_index < static_cast<int>(info.units.size())) {
            const auto& unit = info.units[static_cast<std::size_t>(unit_index)];
            if (unit.buffer_health.has_value()) {
                const auto& bh = unit.buffer_health.value();
                found_health = true;

                switch (bh.motion) {
                case helix::BufferMotion::Compressed:
                    lv_subject_set_string(
                        &state_subject_,
                        lv_tr("Compressed: filament arrives faster than it is used"));
                    break;
                case helix::BufferMotion::Expanded:
                    lv_subject_set_string(
                        &state_subject_,
                        lv_tr("Expanded: the toolhead pulls filament faster than it arrives"));
                    break;
                case helix::BufferMotion::Unknown:
                    if (!bh.state.empty()) {
                        auto s = fmt::format("{}: {}", lv_tr("State"), bh.state);
                        lv_subject_set_string(&state_subject_, s.c_str());
                    } else {
                        lv_subject_set_string(&state_subject_, "");
                    }
                    break;
                }

                if (bh.fault_detection_enabled && bh.distance_to_fault >= 0) {
                    auto d = fmt::format("{:.1f} mm {}", bh.distance_to_fault,
                                         lv_tr("remaining before clog detection triggers"));
                    lv_subject_set_string(&fault_distance_subject_, d.c_str());
                    lv_subject_set_int(&show_distance_subject_, 1);
                } else {
                    lv_subject_set_int(&show_distance_subject_, 0);
                }
            }
        }
        if (!found_health) {
            lv_subject_set_string(&state_subject_, lv_tr("No buffer data available"));
            lv_subject_set_int(&show_distance_subject_, 0);
        }
        break;
    }
    case helix::AmsBufferRows::None:
        if (r.source == helix::BufferSource::Fps) {
            // A pressure sensor with no rows of its own (OpenAMS): the reading
            // is all there is.
            lv_subject_set_int(&type_subject_, 3);
        } else {
            // No buffer this system reports. Every body section binds hidden
            // unless buf_type is 1, 2 or 3, so this message is the dialog's
            // whole body. The modal is reachable from the AMS panel as well as
            // the tile, so it has to answer rather than rely on the tile's gate.
            lv_subject_set_int(&type_subject_, 0);
            lv_subject_set_string(
                &unsupported_subject_,
                lv_tr("This filament system does not report buffer or flow data."));
        }
        break;
    }
    return r;
}

void BufferStatusModal::on_show() {
    wire_cancel_button("btn_close");
    lv_subject_set_int(&flow_help_open_subject_, 0);

    if (dialog()) {
        slider_ = std::make_unique<helix::ui::UiBufferSlider>(
            helix::ui::find_required(dialog(), "buf_slider", get_name()),
            helix::ui::find_required(dialog(), "buf_trace", get_name()), effective_unit_);
    }
    refresh();

    // Every row is re-read whenever a backend sync lands or a backend appears
    // or vanishes, so the modal stays live while it is open. The handler
    // re-reads the backend rather than trusting the tick.
    auto& ams = helix::AmsState::instance();
    revision_observer_ = helix::ui::observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](BufferStatusModal* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
    backend_observer_ = helix::ui::observe<int>(
        ams.get_backend_count_subject(), this,
        [](BufferStatusModal* self, int) { self->refresh(); }, ams.get_subjects_lifetime());

    // Drive the clog bar the dialog authored. Unconditional: it reads the same
    // AmsState subjects the home tile does, and clog_bar_body hides itself when
    // there is no detection, so there is nothing here to gate on.
    if (dialog()) {
        clog_bar_ = std::make_unique<helix::ui::UiClogBar>(dialog());
    }
}

void BufferStatusModal::refresh() {
    // A vanished backend reads as an empty snapshot, which is the unsupported
    // message rather than whatever the last backend said.
    auto* backend = helix::AmsState::instance().get_backend();
    const auto info = backend ? backend->get_system_info() : helix::AmsSystemInfo{};
    const helix::BufferReading r = populate(info, effective_unit_);
    if (slider_) {
        slider_->set_reading(r);
    }
}

void BufferStatusModal::show_for(int effective_unit) {
    auto modal = std::make_unique<BufferStatusModal>();
    modal->effective_unit_ = effective_unit;
    // Stack-owned one-shot: ModalStack frees the instance when its entry goes
    // (#1382); a failed show leaves the unique_ptr to free it.
    Modal::show_owned(std::move(modal), lv_screen_active());
}
