// SPDX-License-Identifier: GPL-3.0-or-later

#include "clog_detection_widget.h"

#include "ui_clog_bar.h"

#include "ams_state.h"
#include "buffer_status_modal.h"
#include "clog_detection_config_modal.h"
#include "core/observer_factory.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "json_utils.h"
#include "panel_widget_registry.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {
void register_clog_detection_widget() {
    register_widget_factory("clog_detection", [](const std::string& instance_id) {
        return std::make_unique<ClogDetectionWidget>(instance_id);
    });

    lv_xml_register_event_cb(nullptr, "on_clog_detection_widget_clicked", [](lv_event_t* /*e*/) {
        if (!AmsState::instance().get_backend())
            return;
        BufferStatusModal::show_for(-1);
    });
}
} // namespace helix

using namespace helix;

ClogDetectionWidget::ClogDetectionWidget(const std::string& instance_id)
    : PanelWidget(instance_id) {
    // Text capacities match AmsState's clog_meter_* buffers: the texts render
    // translated and truncate by bytes.
    auto& subj = instance_subjects();
    meter_.mode = subj.add_int("mode", 0);
    meter_.value = subj.add_int("value", 0);
    meter_.warning = subj.add_int("warning", 0);
    meter_.status = subj.add_int("status", 0);
    meter_.mode_text = subj.add_string("mode_text", 32, "");
    meter_.danger_pct = subj.add_int("danger_pct", 0);
    meter_.peak_pct = subj.add_int("peak_pct", 0);
    meter_.peak_lo_pct = subj.add_int("peak_lo_pct", 0);
    meter_.center_text = subj.add_string("center_text", 32, "");
    meter_.label_left = subj.add_string("label_left", 24, "");
    meter_.label_right = subj.add_string("label_right", 24, "");
    meter_.safe = subj.add_int("safe", 0);
    publish_reading();
}

ClogDetectionWidget::~ClogDetectionWidget() {
    detach();
}

void ClogDetectionWidget::attach(lv_obj_t* widget_obj, lv_obj_t* /*parent_screen*/) {
    widget_obj_ = widget_obj;
    if (!widget_obj_)
        return;

    auto& ams = AmsState::instance();
    revision_obs_ = ui::observe<int>(
        ams.get_clog_meter_revision_subject(), this,
        [](ClogDetectionWidget* self, int /*revision*/) { self->publish_reading(); },
        ams.get_subjects_lifetime(), ui::Dispatch::Immediate);

    clog_bar_ = std::make_unique<ui::UiClogBar>(
        widget_obj_,
        ui::ClogMeterFeed{meter_.mode, meter_.value, meter_.warning, meter_.danger_pct,
                          meter_.peak_pct, meter_.peak_lo_pct, instance_subjects().lifetime()});
    apply_config();
}

void ClogDetectionWidget::detach() {
    revision_obs_.reset();
    clog_bar_.reset();
    widget_obj_ = nullptr;
}

void ClogDetectionWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int /*width_px*/,
                                          int /*height_px*/) {
    if (clog_bar_)
        clog_bar_->relayout();
}

bool ClogDetectionWidget::on_edit_configure() {
    spdlog::info("[ClogDetectionWidget] Configure requested - showing config modal");
    config_modal_ = std::make_unique<ClogDetectionConfigModal>(
        id(), panel_id(), [this](int source, int danger_threshold) {
            config_["source"] = source;
            config_["danger_threshold"] = danger_threshold;
            apply_config();
        });
    config_modal_->show(lv_screen_active());
    return false;
}

void ClogDetectionWidget::set_config(const nlohmann::json& config) {
    config_ = config;
}

void ClogDetectionWidget::apply_config() {
    source_ = json_util::read_integer_field(config_, "source").value_or(0);
    danger_threshold_ = json_util::read_integer_field(config_, "danger_threshold").value_or(0);
    publish_reading();

    spdlog::debug("[ClogDetectionWidget] {} applied config: source={}, threshold={}", id(), source_,
                  danger_threshold_);
}

void ClogDetectionWidget::publish_reading() {
    AmsState::instance().publish_clog_meter(meter_, source_, danger_threshold_);
}
