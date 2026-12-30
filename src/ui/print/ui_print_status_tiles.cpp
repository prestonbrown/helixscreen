// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_status_tiles.h"

#include "ui_event_safety.h"
#include "ui_plate_glow.h"
#include "ui_temperature_utils.h"

#include "app_globals.h"
#include "core/breakpoint.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/temp_unit_subject.h"
#include "core/text_io.h"
#include "core/timer_guard.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "format_utils.h"
#include "led/led_controller.h"
#include "light_button_config.h"
#include "lvgl.h"
#include "moonraker_manager.h"
#include "panel_widget_size.h"
#include "plate_glow.h"
#include "print_start_collector.h"
#include "print_start_phase_label.h"
#include "printer_capabilities_state.h"
#include "printer_fan_state.h"
#include "printer_image_manager.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/callout_chip.h"
#include "tool_state.h"
#include "tune_controller.h"

#include <lvgl/src/misc/cache/lv_cache.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>

namespace helix::ui {

namespace {

constexpr uint32_t kUpdateDelayMs = 16;

struct ChipSpec {
    CalloutKind kind;
    const char* key;
    const char* icon;
};

// Indexed by PrintStatusChip.
constexpr ChipSpec kChips[kPrintStatusChipCount] = {
    {CalloutKind::Nozzle, "nozzle", "heater"},
    {CalloutKind::Bed, "bed", "radiator"},
    {CalloutKind::Chamber, "chamber", "fridge_industrial"},
    {CalloutKind::Fan, "part_fan", "fan"},
    {CalloutKind::HotendFan, "hotend_fan", "fan"},
    {CalloutKind::AuxFan, "aux_fan", "fan"},
    {CalloutKind::Light, "light", "lightbulb_on"},
    {CalloutKind::SpeedFlow, "speed_flow", "speed"},
    {CalloutKind::OtherTools, "other_tools", "heater"},
};

constexpr size_t index_of(PrintStatusChip c) {
    return static_cast<size_t>(c);
}

bool is_heater(PrintStatusChip c) {
    return c == PrintStatusChip::Nozzle || c == PrintStatusChip::Bed ||
           c == PrintStatusChip::Chamber;
}

/// Chips that draw a heat-up bar.
bool has_progress(PrintStatusChip c) {
    return is_heater(c) || c == PrintStatusChip::OtherTools;
}

int subject_int_or_zero(lv_subject_t* s) {
    return s ? lv_subject_get_int(s) : 0;
}

void set_int(lv_subject_t* s, int v) {
    if (lv_subject_get_int(s) != v) {
        lv_subject_set_int(s, v);
    }
}

/// A value longer than the buffer is cut on a codepoint boundary, so a
/// translated string never ends in half a character.
void set_string(lv_subject_t* s, char* buf, size_t size, const std::string& v) {
    const std::string_view fit = helix::text_io::utf8_prefix(v, size - 1);
    if (fit == buf) {
        return;
    }
    std::snprintf(buf, size, "%.*s", static_cast<int>(fit.size()), fit.data());
    lv_subject_set_string(s, buf);
}

bool lined_or_pinned(CalloutMode m) {
    return m == CalloutMode::BothSides || m == CalloutMode::OneSide || m == CalloutMode::Pinned ||
           m == CalloutMode::Staggered || m == CalloutMode::RowBelow;
}

/// Portrait at micro or tiny with the tiles side by side: the tiles are too
/// narrow for chips beside the picture, so the chips may take a row under both.
bool row_below_offered() {
    const auto value = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        return s ? lv_subject_get_int(s) : -1;
    };
    const int bp = value(helix::kBreakpointSubjectName);
    return value("ui_is_portrait") == 1 && bp >= 0 && bp <= static_cast<int>(UiBreakpoint::Tiny) &&
           value("ps_arrangement") == 0;
}

/// A fan chip names the role its slot fills, whichever fan fills it.
const char* fan_chip_label(PrintStatusChip c) {
    const FanRole role = c == PrintStatusChip::PartFan     ? FanRole::Part
                         : c == PrintStatusChip::HotendFan ? FanRole::Hotend
                                                           : FanRole::Aux;
    return lv_tr(fan_role_label(role, FanLabelLength::Chip));
}

std::string step_time(const PreprintStepRow& row) {
    if (row.seconds < 0) {
        return {};
    }
    return helix::format::duration(row.seconds);
}

} // namespace

const char* print_status_chip_key(PrintStatusChip chip) {
    return kChips[index_of(chip)].key;
}

PrintStatusTiles::PrintStatusTiles(PrinterState& printer_state, Host host)
    : printer_state_(printer_state), host_(std::move(host)),
      exact_image_(
          "PrintStatusTiles",
          [this]() -> lv_obj_t* {
              lv_obj_t* root = host_.root ? host_.root() : nullptr;
              return root ? lv_obj_find_by_name(root, "ps_printer_image") : nullptr;
          },
          // The XML binds the picture's src, so the chosen copy goes through it.
          [this](lv_obj_t*, const std::string& path) {
              set_string(&image_src_, image_src_buf_, sizeof(image_src_buf_), path);
          }) {
    checklist_source_ = []() -> std::optional<PreprintChecklistInput> {
        auto* mgr = get_moonraker_manager();
        auto collector = mgr ? mgr->print_start_collector() : nullptr;
        if (!collector) {
            return std::nullopt;
        }
        return collector->checklist_input();
    };
    use_displayed_image();
}

PrintStatusTiles::~PrintStatusTiles() {
    cancel_update_timer();
    lifetime_.invalidate();
}

void PrintStatusTiles::init_subjects(SubjectManager& subjects) {
    if (subjects_ready_) {
        return;
    }
    for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
        ChipSubjects& c = chips_[i];
        const std::string key = kChips[i].key;
        std::string* names = &chip_names_[i * kChipSubjectCount];
        names[0] = "ps_chip_" + key + "_shown";
        names[1] = "ps_chip_" + key + "_text";
        names[2] = "ps_chip_" + key + "_tone";
        names[3] = "ps_glow_" + key;
        names[4] = "ps_chip_" + key + "_progress";
        names[5] = "ps_line_" + key;
        names[6] = "ps_chip_" + key + "_state";
        c.shown.init_int(0);
        c.text.init_string(c.text_buf, nullptr, sizeof(c.text_buf), "");
        c.tone.init_int(static_cast<int>(ChipTone::Normal));
        c.glow.init_int(0);
        c.progress.init_int(-1);
        c.line.init_int(0);
        c.state.init_int(0);
        lv_subject_t* each[] = {&c.shown,    &c.text, &c.tone, &c.glow,
                                &c.progress, &c.line, &c.state};
        for (size_t n = 0; n < kChipSubjectCount; ++n) {
            subjects.publish(names[n].c_str(), each[n]);
        }
    }
    image_src_.init_string(image_src_buf_, nullptr, sizeof(image_src_buf_), "");
    subjects.publish("ps_printer_image_src", &image_src_);
    callout_mode_.init_int(static_cast<int>(CalloutMode::ImageOnly));
    subjects.publish("ps_callout_mode", &callout_mode_);
    toolhead_merged_.init_int(0);
    subjects.publish("ps_toolhead_merged", &toolhead_merged_);
    toolhead_text_.init_string(toolhead_text_buf_, nullptr, sizeof(toolhead_text_buf_), "");
    subjects.publish("ps_chip_toolhead_text", &toolhead_text_);

    for (size_t i = 0; i < kPreprintChecklistMaxRows; ++i) {
        StepSubjects& s = steps_[i];
        std::string* names = &step_names_[i * 3];
        names[0] = "ps_step_" + std::to_string(i) + "_name";
        names[1] = "ps_step_" + std::to_string(i) + "_time";
        names[2] = "ps_step_" + std::to_string(i) + "_status";
        s.name.init_string(s.name_buf, nullptr, sizeof(s.name_buf), "");
        s.time.init_string(s.time_buf, nullptr, sizeof(s.time_buf), "");
        s.status.init_int(static_cast<int>(PreprintStepStatus::Upcoming));
        subjects.publish(names[0].c_str(), &s.name);
        subjects.publish(names[1].c_str(), &s.time);
        subjects.publish(names[2].c_str(), &s.status);
    }
    step_count_.init_int(0);
    subjects.publish("ps_step_count", &step_count_);
    step_position_text_.init_string(step_position_buf_, nullptr, sizeof(step_position_buf_), "");
    subjects.publish("ps_step_position_text", &step_position_text_);
    step_current_name_.init_string(step_current_name_buf_, nullptr, sizeof(step_current_name_buf_),
                                   "");
    subjects.publish("ps_step_current_name", &step_current_name_);
    step_current_time_.init_string(step_current_time_buf_, nullptr, sizeof(step_current_time_buf_),
                                   "");
    subjects.publish("ps_step_current_time", &step_current_time_);
    step_message_.init_int(0);
    subjects.publish("ps_step_message", &step_message_);
    subjects_ready_ = true;

    const auto update = [](PrintStatusTiles* self, int) { self->request_update(); };
    auto& leds = helix::led::LedController::instance();
    led_version_observer_ = observe<int>(leds.get_led_state_version_subject(), this, update,
                                         leds.get_subjects_lifetime());
    led_controllable_observer_ = observe<int>(leds.get_led_controllable_subject(), this, update,
                                              leds.get_subjects_lifetime());
    auto& tools = ToolState::instance();
    tool_badge_observer_ = observe<int>(tools.get_show_tool_badge_subject(), this, update,
                                        tools.get_subjects_lifetime());
    tool_badge_text_observer_ = observe<const char*>(
        tools.get_tool_badge_text_subject(), this,
        [](PrintStatusTiles* self, const char*) { self->request_update(); },
        tools.get_subjects_lifetime());
    const SubjectLifetime ps = printer_state_.get_subjects_lifetime();
    print_active_observer_ =
        observe<int>(printer_state_.print_state().get_print_active_subject(), this, update, ps);
    message_observer_ = observe<const char*>(
        printer_state_.print_state().get_display_message_subject(), this,
        [](PrintStatusTiles* self, const char*) { self->update_step_message(); }, ps);
    message_current_observer_ = observe<int>(
        printer_state_.print_state().get_preparing_message_visible_subject(), this,
        [](PrintStatusTiles* self, int) { self->update_step_message(); }, ps);
    max_accel_observer_ = observe<int>(
        printer_state_.motion_state().get_max_accel_subject(), this,
        [](PrintStatusTiles* self, int) { self->request_value_update(); }, ps);
    const auto heaters = [](PrintStatusTiles* self, int) { self->request_heater_update(); };
    nozzle_power_observer_ = observe<int>(
        printer_state_.get_heater_power_subject(HeaterType::Nozzle), this, heaters, ps);
    bed_power_observer_ =
        observe<int>(printer_state_.get_heater_power_subject(HeaterType::Bed), this, heaters, ps);
    chamber_power_observer_ = observe<int>(
        printer_state_.get_heater_power_subject(HeaterType::Chamber), this, heaters, ps);
    // The chips format their readings in the display unit.
    temp_unit_observer_ = helix::ui::observe_temp_unit_change(
        this, [](PrintStatusTiles* self) { self->request_update(); });
    // The other-tools chip follows every head, and which heads there are.
    const auto heads_changed = [](PrintStatusTiles* self, int) {
        self->watch_extruders();
        self->request_update();
    };
    auto& temps = printer_state_.temperature_state();
    extruder_version_observer_ = observe<int>(temps.get_extruder_version_subject(), this,
                                              heads_changed, temps.get_subjects_lifetime());
    tools_version_observer_ = observe<int>(tools.get_tools_version_subject(), this, heads_changed,
                                           tools.get_subjects_lifetime());
    watch_extruders();

    // The same inputs the home printer image follows.
    const auto image_changed = [](PrintStatusTiles* self, int) {
        self->image_stale_ = true;
        self->request_update();
    };
    image_observers_.clear();
    auto& images = PrinterImageManager::instance();
    image_observers_.push_back(observe<int>(images.get_image_changed_subject(), this, image_changed,
                                            images.get_subjects_lifetime()));
    image_observers_.push_back(observe<const char*>(
        printer_state_.profile_state().get_printer_type_subject(), this,
        [](PrintStatusTiles* self, const char*) {
            self->image_stale_ = true;
            self->request_update();
        },
        ps));
    for (const auto& in : PrinterImageManager::detection_inputs()) {
        image_observers_.push_back(observe<int>(
            in.subject, this,
            [](PrintStatusTiles* self, int) {
                if (self->detection_watch_.changed()) {
                    self->image_stale_ = true;
                    self->request_update();
                }
            },
            in.lifetime));
    }
}

void PrintStatusTiles::deinit() {
    cancel_update_timer();
    // A generation landing after this would write a subject being torn down.
    exact_image_.cancel();
    led_version_observer_.reset();
    led_controllable_observer_.reset();
    tool_badge_observer_.reset();
    tool_badge_text_observer_.reset();
    nozzle_power_observer_.reset();
    bed_power_observer_.reset();
    chamber_power_observer_.reset();
    temp_unit_observer_.reset();
    print_active_observer_.reset();
    message_observer_.reset();
    message_current_observer_.reset();
    extruder_version_observer_.reset();
    tools_version_observer_.reset();
    extruder_watches_.clear();
    image_observers_.clear();
    subjects_ready_ = false;
}

void PrintStatusTiles::set_fans(const std::string& part, const std::string& hotend,
                                const std::string& aux) {
    part_fan_ = part;
    hotend_fan_ = hotend;
    aux_fan_ = aux;
    request_update();
}

void PrintStatusTiles::cancel_update_timer() {
    lv_timer_cancel_safe(update_timer_);
    update_timer_ = nullptr;
    pending_passes_ = 0;
}

void PrintStatusTiles::request_update() {
    schedule_update(kFullPass);
}

void PrintStatusTiles::request_value_update() {
    schedule_update(kValuePass);
}

void PrintStatusTiles::request_heater_update() {
    schedule_update(kHeaterPass);
    if (subjects_ready_ && !showing()) {
        // A heat-up bar starts at the reading when its target changed, seen or not.
        for (auto c : {PrintStatusChip::Nozzle, PrintStatusChip::Bed, PrintStatusChip::Chamber}) {
            heater(c, false);
        }
    }
}

void PrintStatusTiles::request_extruder_update() {
    schedule_update(kHeaterPass);
    if (subjects_ready_ && !showing()) {
        other_tool_readings();
    }
}

bool PrintStatusTiles::showing() const {
    lv_obj_t* root = host_.root ? host_.root() : nullptr;
    if (!root || showing_ == Showing::No) {
        return false;
    }
    // Not asked while active: a panel sliding in is still off screen.
    return showing_ == Showing::Yes || lv_obj_is_visible(root);
}

void PrintStatusTiles::set_showing(Showing showing) {
    showing_ = showing;
    if (showing != Showing::Yes) {
        if (showing == Showing::No) {
            cancel_update_timer();
        }
        return;
    }
    if (lv_obj_t* root = host_.root ? host_.root() : nullptr) {
        // Chips are placed from measured sizes.
        lv_obj_update_layout(root);
    }
    refresh_checklist();
    update_now();
}

const PrintStatusTiles::Widgets& PrintStatusTiles::widgets_for(lv_obj_t* root) {
    if (widgets_.root == root) {
        return widgets_;
    }
    widgets_ = {};
    widgets_.root = root;
    if (!root) {
        return widgets_;
    }
    Widgets& w = widgets_;
    w.area = lv_obj_find_by_name(root, "ps_printer_area");
    // From the root: in the row-below mode the chips live outside the area.
    for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
        const std::string key = kChips[i].key;
        w.chip[i] = w.area ? lv_obj_find_by_name(root, ("ps_chip_" + key).c_str()) : nullptr;
        if (w.area) {
            w.line[i] = lv_obj_find_by_name(w.area, ("ps_line_" + key).c_str());
            w.glow[i] = lv_obj_find_by_name(w.area, ("ps_glow_" + key).c_str());
        }
    }
    if (w.area) {
        w.image = lv_obj_find_by_name(w.area, "ps_printer_image");
        w.layer = lv_obj_find_by_name(w.area, "ps_callout_layer");
    }
    w.row = lv_obj_find_by_name(root, "ps_chip_row");
    w.toolhead = lv_obj_find_by_name(root, "ps_chip_toolhead");
    return widgets_;
}

void PrintStatusTiles::schedule_update(unsigned pass) {
    if (!subjects_ready_ || !showing()) {
        return;
    }
    pending_passes_ |= pass;
    if (update_timer_) {
        return;
    }
    // Deferred: a burst of readings lays out once, and sizes are read only
    // after the frame has laid the tile out.
    update_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusTiles] update_timer");
            auto* self = static_cast<PrintStatusTiles*>(lv_timer_get_user_data(timer));
            if (self) {
                const unsigned passes = self->pending_passes_;
                self->update_timer_ = nullptr;
                self->pending_passes_ = 0;
                if (!self->showing()) {
                    // Covered since the request; set_showing(Yes) reads everything again.
                } else if (passes & kFullPass) {
                    self->update_now();
                } else {
                    self->update_values(passes);
                }
            }
            lv_timer_delete(timer);
            LVGL_SAFE_EVENT_CB_END();
        },
        kUpdateDelayMs, this);
    lv_timer_set_repeat_count(update_timer_, 1);
}

void PrintStatusTiles::on_tree_destroyed() {
    cancel_update_timer();
    exact_image_.cancel();
    exact_image_.forget_displayed();
    last_mode_ = CalloutMode::ImageOnly;
    laid_out_ = {};
    widgets_ = {};
    others_shown_ = false;
    for (auto& c : chips_) {
        c.painted.valid = false;
    }
}

namespace {
/// A heater chip ends in its heater_status glyph; room for the widest one keeps its
/// width the same whatever state it shows.
int heater_status_px(const CalloutChipMetrics& m) {
    int status_glyph = 0;
    for (const char* g : {"fire", "check", "cooldown", "alpha_a_circle"}) {
        status_glyph = std::max(status_glyph, m.icon_px(g));
    }
    return m.col_gap + status_glyph;
}

bool is_fan(PrintStatusChip c) {
    return c == PrintStatusChip::PartFan || c == PrintStatusChip::HotendFan ||
           c == PrintStatusChip::AuxFan;
}

/// The icons beside a chip's label.
int chip_icons_px(const CalloutChipMetrics& m, size_t i) {
    return m.icon_px(kChips[i].icon) +
           (is_heater(static_cast<PrintStatusChip>(i)) ? heater_status_px(m) : 0);
}

/// Heater duty rides along only where the last layout put chips in a column and the
/// wider text still fits it.
const ChipContent& heater_shown(const ChipContent& plain, const ChipContent& with_power,
                                const CalloutChipMetrics& m, int icons, int column_w,
                                CalloutMode mode) {
    if (with_power.text != plain.text &&
        heater_power_fits(mode, widget_size::current_breakpoint(), m.chip_w(icons, with_power.text),
                          column_w)) {
        return with_power;
    }
    return plain;
}

/// The reading when the target last changed: where the heat-up bar starts.
template <typename HeatStart> int track_heat_start(HeatStart& h, int current, int target) {
    if (target != h.target) {
        h.target = target;
        h.start = current;
    }
    return h.start;
}
} // namespace

int PrintStatusTiles::heat_start(PrintStatusChip chip, int current, int target) {
    return track_heat_start(heat_starts_[index_of(chip)], current, target);
}

std::vector<OtherToolReading> PrintStatusTiles::other_tool_readings() {
    auto& tools = ToolState::instance();
    auto& temps = printer_state_.temperature_state();
    std::vector<OtherToolReading> out;
    const ui::ToolNumberStyle style = ui::active_tool_number_style();
    for (const OtherHead& head :
         other_heads(tools.physical_heads(), tools.active_tool_index(), tools.heads_share_heater(),
                     temps.active_extruder_name())) {
        OtherToolReading r = other_tool_label(
            style, tools.head_identity(tools.physical_heads()[static_cast<size_t>(head.head)]));
        r.current_deci =
            temperature::displayed_reading_deci(temps.get_extruder_temp_subject(head.extruder));
        r.target_deci = subject_int_or_zero(temps.get_extruder_target_subject(head.extruder));
        r.start_deci =
            track_heat_start(other_heat_starts_[head.extruder], r.current_deci, r.target_deci);
        out.push_back(std::move(r));
    }
    return out;
}

void PrintStatusTiles::watch_extruders() {
    extruder_watches_.clear();
    auto& temps = printer_state_.temperature_state();
    extruder_watches_.reserve(temps.extruders().size());
    const auto update = [](PrintStatusTiles* self, int) { self->request_extruder_update(); };
    for (const auto& [name, info] : temps.extruders()) {
        ExtruderWatch& w = extruder_watches_.emplace_back();
        if (lv_subject_t* t = temps.get_extruder_temp_subject(name, w.temp_lifetime)) {
            w.temp = observe<int>(t, this, update, w.temp_lifetime);
        }
        if (lv_subject_t* t = temps.get_extruder_target_subject(name, w.target_lifetime)) {
            w.target = observe<int>(t, this, update, w.target_lifetime);
        }
    }
}

std::string PrintStatusTiles::tool_badge() const {
    auto& tools = ToolState::instance();
    if (subject_int_or_zero(tools.get_show_tool_badge_subject()) == 0) {
        return {};
    }
    const char* t = lv_subject_get_string(tools.get_tool_badge_text_subject());
    return t ? t : "";
}

ChipContent PrintStatusTiles::heater(PrintStatusChip chip, bool show_power, bool target_shows) {
    auto& temps = printer_state_.temperature_state();
    bool present = true;
    int current = 0, target = 0;
    HeaterType type = HeaterType::Nozzle;
    ChamberMode mode = ChamberMode::Heating;
    std::string badge;
    switch (chip) {
    case PrintStatusChip::Nozzle: {
        current = temperature::displayed_reading_deci(temps.get_active_extruder_temp_subject());
        target = subject_int_or_zero(temps.get_active_extruder_target_subject());
        badge = tool_badge();
        break;
    }
    case PrintStatusChip::Bed:
        type = HeaterType::Bed;
        current = temperature::displayed_reading_deci(temps.get_bed_temp_subject());
        target = subject_int_or_zero(temps.get_bed_target_subject());
        break;
    default: {
        type = HeaterType::Chamber;
        auto& caps = printer_state_.capabilities_state();
        present = subject_int_or_zero(caps.subject(Capability::HasChamber)) != 0;
        current = temperature::displayed_reading_deci(temps.get_chamber_temp_subject());
        // The effective setpoint: a parked chamber holds its target on the fan.
        target = subject_int_or_zero(temps.get_chamber_effective_target_subject());
        mode = static_cast<ChamberMode>(subject_int_or_zero(temps.get_chamber_mode_subject()));
        break;
    }
    }
    const auto status = temperature::classify_heater_status(
        current, target, subject_int_or_zero(printer_state_.get_heater_power_subject(type)), mode);
    const bool printing = host_.printing && host_.printing();
    // A chamber's temperature matters to the print whether or not its heater runs.
    ChipContent c = heater_chip(present, current, target, status, printing, show_power, badge,
                                heat_start(chip, current, target), chip == PrintStatusChip::Chamber,
                                target_shows);
    // The plate and the chamber glow by how hot they are, at target or cooling as
    // much as climbing.
    if (chip == PrintStatusChip::Bed && present)
        c.glow = bed_glow_level(current);
    if (chip == PrintStatusChip::Chamber && present)
        c.glow = chamber_glow_level(current);
    return c;
}

ChipContent PrintStatusTiles::fan(PrintStatusChip chip, bool labeled) {
    const std::string& name = chip == PrintStatusChip::PartFan     ? part_fan_
                              : chip == PrintStatusChip::HotendFan ? hotend_fan_
                                                                   : aux_fan_;
    if (name.empty()) {
        return {};
    }
    auto& fans = printer_state_.fan_state();
    bool automatic = false;
    for (const auto& f : fans.get_fans()) {
        if (f.object_name == name) {
            automatic = !f.is_controllable;
            break;
        }
    }
    return fan_chip(kChips[index_of(chip)].kind, fan_chip_label(chip), true,
                    subject_int_or_zero(fans.get_fan_speed_subject(name)), automatic, labeled);
}

ChipContent PrintStatusTiles::speed_flow() {
    // Speed and flow say nothing while no job runs.
    if (subject_int_or_zero(printer_state_.print_state().get_print_active_subject()) == 0) {
        return {};
    }
    return speed_flow_chip(host_.speed_pct ? host_.speed_pct() : 100,
                           host_.flow_pct ? host_.flow_pct() : 100, host_.speed_text());
}

std::array<ChipContent, kPrintStatusChipCount> PrintStatusTiles::decide_chips(bool show_power,
                                                                              bool labeled) {
    std::array<ChipContent, kPrintStatusChipCount> out;
    for (auto c : {PrintStatusChip::Nozzle, PrintStatusChip::Bed, PrintStatusChip::Chamber}) {
        out[index_of(c)] = heater(c, show_power);
    }
    for (auto c : {PrintStatusChip::PartFan, PrintStatusChip::HotendFan, PrintStatusChip::AuxFan}) {
        out[index_of(c)] = fan(c, labeled);
    }
    out[index_of(PrintStatusChip::Light)] =
        light_chip(subject_int_or_zero(
                       helix::led::LedController::instance().get_led_controllable_subject()) != 0,
                   helix::home_light_buttons_lit());
    out[index_of(PrintStatusChip::SpeedFlow)] = speed_flow();
    // Unmeasured here: update_now() sizes it to the room the layout gives it.
    out[index_of(PrintStatusChip::OtherTools)] =
        other_tools_chip(other_tool_readings(), [](const std::string&) { return true; });
    return out;
}

void PrintStatusTiles::publish(PrintStatusChip chip, const ChipContent& c, bool shown, bool glow,
                               bool line) {
    ChipSubjects& s = chips_[index_of(chip)];
    set_string(&s.text, s.text_buf, sizeof(s.text_buf), c.text);
    set_int(&s.tone, static_cast<int>(c.tone));
    set_int(&s.progress, has_progress(chip) ? c.progress_pct : -1);
    set_int(&s.state, is_heater(chip) ? c.status_state : 0);
    set_int(&s.glow, glow ? std::max(1, c.glow) : 0);
    set_int(&s.line, line ? 1 : 0);
    set_int(&s.shown, shown ? 1 : 0);
    if (has_progress(chip)) {
        paint_heat_chip(chip, c);
    }
}

void PrintStatusTiles::paint_heat_chip(PrintStatusChip chip, const ChipContent& c) {
    using namespace ui::temperature;
    lv_obj_t* root = host_.root ? host_.root() : nullptr;
    if (!root) {
        return;
    }
    auto& painted = chips_[index_of(chip)].painted;
    // Theme colors are looked up here, so a theme change repaints on the next reading.
    const lv_color_t color = get_heating_state_color(c.heat);
    const bool warn = c.tone == ChipTone::Warn;
    const bool off_target = heater_off_target(c.heat);
    if (painted.valid && lv_color_eq(painted.color, color) && painted.warn == warn &&
        painted.off_target == off_target) {
        return;
    }
    painted = {true, color, warn, off_target};

    const auto paint = [&](lv_obj_t* obj) {
        if (!obj) {
            return;
        }
        lv_obj_t* text = lv_obj_find_by_name(obj, "chip_text");
        lv_obj_t* bar = lv_obj_find_by_name(obj, "chip_progress");
        if (text && (warn || (!is_heater(chip) && !off_target))) {
            lv_obj_remove_local_style_prop(text, LV_STYLE_TEXT_COLOR, LV_PART_MAIN);
        } else if (text) {
            // DECLARATIVE_OK: heat color comes from get_heating_state_color()
            lv_obj_set_style_text_color(text, color, LV_PART_MAIN);
        }
        // A heater chip's icon has its own HeaterIconBinder; this one lists several heads.
        if (lv_obj_t* glyph = lv_obj_find_by_name(obj, "chip_glyph")) {
            if (off_target) {
                // DECLARATIVE_OK: heat color comes from get_heating_state_color()
                lv_obj_set_style_text_color(glyph, color, LV_PART_MAIN);
            } else {
                lv_obj_remove_local_style_prop(glyph, LV_STYLE_TEXT_COLOR, LV_PART_MAIN);
            }
        }
        if (off_target && !warn) {
            // DECLARATIVE_OK: heat color comes from get_heating_state_color()
            lv_obj_set_style_border_color(obj, color, LV_PART_MAIN);
        } else {
            lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_COLOR, LV_PART_MAIN);
        }
        if (bar) {
            // DECLARATIVE_OK: heat color comes from get_heating_state_color()
            lv_obj_set_style_bg_color(bar, color, LV_PART_INDICATOR);
        }
    };
    const std::string key(kChips[index_of(chip)].key);
    paint(lv_obj_find_by_name(root, ("ps_chip_" + key).c_str()));
    if (chip == PrintStatusChip::Nozzle) {
        paint(lv_obj_find_by_name(root, "ps_chip_toolhead"));
    }
    // Bed and chamber glows take their color from the XML; the others take the heat's.
    lv_obj_t* glow = chip == PrintStatusChip::Bed || chip == PrintStatusChip::Chamber
                         ? nullptr
                         : lv_obj_find_by_name(root, ("ps_glow_" + key).c_str());
    if (glow) {
        // DECLARATIVE_OK: heat color comes from get_heating_state_color()
        lv_obj_set_style_image_recolor(glow, color, LV_PART_MAIN);
    }
}

PrintStatusTiles::Image PrintStatusTiles::current_image() const {
    Image img;
    if (image_stale_) {
        // An import can rewrite the image under the same path, so the decoded
        // copy and the size read from it go too.
        if (!image_path_.empty()) {
            lv_image_cache_drop(image_path_.c_str());
        }
        natural_size_path_.clear();
        lv_display_t* disp = lv_display_get_default();
        image_path_ = PrinterImageManager::instance().get_displayed_image_path(
            disp ? lv_display_get_horizontal_resolution(disp) : 800);
        image_stale_ = false;
    }
    img.path = image_path_;
    if (img.path.empty()) {
        return img;
    }
    if (natural_size_path_ != img.path) {
        lv_image_header_t hdr;
        if (lv_image_decoder_get_info(img.path.c_str(), &hdr) != LV_RESULT_OK) {
            return img;
        }
        natural_size_path_ = img.path;
        natural_w_ = static_cast<int>(hdr.w);
        natural_h_ = static_cast<int>(hdr.h);
    }
    img.natural_w = natural_w_;
    img.natural_h = natural_h_;
    img.regions = lookup_image_regions(printer_image_region_key(img.path), natural_w_, natural_h_);
    return img;
}

void PrintStatusTiles::update_now() {
    cancel_update_timer();
    if (!subjects_ready_) {
        return;
    }

    auto contents = decide_chips(false, true);
    // The same chips with their labels left off, for a layout that sheds them.
    auto bare = decide_chips(false, false);
    lv_obj_t* root = host_.root ? host_.root() : nullptr;
    const Widgets& w = widgets_for(root);
    lv_obj_t* area = w.area;
    const auto& chip_objs = w.chip;
    lv_obj_t* probe = nullptr;
    for (size_t i = 0; i < kPrintStatusChipCount && !probe; ++i) {
        probe = chip_objs[i];
    }

    laid_out_ = {};
    if (!area || !probe) {
        // No printer tile in this tree: the chips publish their content alone.
        for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
            const auto chip = static_cast<PrintStatusChip>(i);
            publish(chip, contents[i], contents[i].shown, false, false);
        }
        return;
    }

    const CalloutChipMetrics m = measure_callout_chip(probe);
    // A rewrite under the same path needs the picture shown and checked again.
    if (image_stale_) {
        exact_image_.forget_displayed();
    }
    const Image image = image_source_ ? image_source_() : Image{};

    // What each chip shows decides the mode, at representative readings so a
    // digit coming or going never moves the picture: a heater heating or
    // holding, a fan at full speed, labeled and not, speed and flow at 100%.
    const std::string badge = tool_badge();
    const std::vector<OtherToolReading> others = other_tool_readings();
    others_shown_ = !others.empty();
    const auto worst = [&](PrintStatusChip c, bool labeled) -> std::string {
        switch (c) {
        case PrintStatusChip::Nozzle:
            return heater_budget_text(badge);
        case PrintStatusChip::Bed:
        case PrintStatusChip::Chamber:
            return heater_budget_text({});
        case PrintStatusChip::PartFan:
        case PrintStatusChip::HotendFan:
        case PrintStatusChip::AuxFan:
            return fan_chip(kChips[index_of(c)].kind, fan_chip_label(c), true, 100, false, labeled)
                .text;
        case PrintStatusChip::Light:
            return {};
        case PrintStatusChip::SpeedFlow:
            return {}; // measured from its ChipContent, lead value included
        case PrintStatusChip::OtherTools:
            return other_tools_budget_text(others);
        }
        return {};
    };
    const PrimaryFanSlots fan_slots = printer_state_.fan_state().possible_primary_fan_slots();
    const auto in_budget = [&](PrintStatusChip c) {
        switch (c) {
        case PrintStatusChip::Nozzle:
        case PrintStatusChip::Bed:
        case PrintStatusChip::SpeedFlow:
            return true;
        case PrintStatusChip::Chamber: {
            auto& caps = printer_state_.capabilities_state();
            return subject_int_or_zero(caps.subject(Capability::HasChamber)) != 0;
        }
        // What the printer's fans can fill, not which fan fills a slot now: a
        // fan moving between slots must not change the mode.
        case PrintStatusChip::PartFan:
            return fan_slots.part;
        case PrintStatusChip::HotendFan:
            return fan_slots.hotend;
        case PrintStatusChip::AuxFan:
            return fan_slots.aux;
        case PrintStatusChip::Light:
            return contents[index_of(c)].shown;
        case PrintStatusChip::OtherTools:
            return !others.empty();
        }
        return false;
    };

    std::array<int, kPrintStatusChipCount> icons{}, budget_w{}, budget_bare_w{};
    // The worst case of a chip budgeted from its ChipContent; its lines set the chip's height.
    std::array<std::string, kPrintStatusChipCount> budget_text;
    // The worst case in a compact mode: bare text, as a pinned or staggered chip shows it.
    std::array<std::string, kPrintStatusChipCount> compact_budget_text;
    int column_w = 0;
    const auto width_of = [&](size_t i, const ChipContent& c) {
        return m.chip_w(icons[i], c.text);
    };
    for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
        const auto chip = static_cast<PrintStatusChip>(i);
        icons[i] = chip_icons_px(m, i);
        if (!in_budget(chip)) {
            budget_w[i] = 0;
        } else if (chip == PrintStatusChip::SpeedFlow) {
            const ChipContent b = speed_flow_budget_chip();
            budget_w[i] = width_of(i, b);
            budget_text[i] = b.text;
            compact_budget_text[i] = b.text;
        } else {
            budget_w[i] = m.chip_w(icons[i], worst(chip, true));
            compact_budget_text[i] = worst(chip, false);
        }
        if (in_budget(chip) && is_fan(chip)) {
            budget_bare_w[i] = m.chip_w(icons[i], worst(chip, false));
        }
        column_w = std::max(column_w, budget_w[i]);
    }

    // The other-tools chip says as much as the column it shares holds.
    {
        const size_t i = index_of(PrintStatusChip::OtherTools);
        // A count of the heads left off only means something beside a labeled list.
        contents[i] = other_tools_chip(
            others, [&](const std::string& t) { return m.chip_w(icons[i], t) <= column_w; },
            !callout_mode_is_compact(last_mode_));
        bare[i] = contents[i];
    }

    const auto with_power = decide_chips(true, true);
    for (auto c : {PrintStatusChip::Nozzle, PrintStatusChip::Bed, PrintStatusChip::Chamber}) {
        const size_t i = index_of(c);
        contents[i] = heater_shown(contents[i], with_power[i], m, icons[i], column_w, last_mode_);
    }
    laid_out_.column_w = column_w;

    const bool printing = host_.printing && host_.printing();
    CalloutPresenter::Parts parts;
    parts.area = area;
    parts.image = w.image;
    for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
        const auto chip = static_cast<PrintStatusChip>(i);
        CalloutPresenter::Chip part;
        part.kind = kChips[i].kind;
        part.chip = chip_objs[i];
        part.line = w.line[i];
        part.glow = w.glow[i];
        part.in_budget = in_budget(chip);
        part.active = contents[i].shown;
        part.expendable = contents[i].expendable;
        part.budget_expendable = phase_budget_expendable(part.kind, printing);
        part.glowing = contents[i].glow;
        // Everything beside the chip's own label, which bounds the label's width.
        part.icons = icons[i];
        part.w_budget = budget_w[i];
        part.w_full = part.active ? width_of(i, contents[i]) : 0;
        if (is_fan(chip)) {
            part.w_budget_unlabeled = budget_bare_w[i];
            part.w_full_unlabeled = part.active ? m.chip_w(icons[i], bare[i].text) : 0;
        }
        // Compact chips carry no labels. Their icons hide, except a heater's
        // status glyph; an icon-only chip keeps its icon.
        const auto compact_beside = [&](const std::string& text) {
            return text.empty() ? icons[i] : is_heater(chip) ? heater_status_px(m) : 0;
        };
        const ChipContent& b = bare[i];
        part.icons_compact = compact_beside(b.text);
        part.w_compact =
            part.active ? compact_callout_chip_w(probe, b.text, part.icons_compact) : 0;
        part.w_compact_budget = part.in_budget
                                    ? compact_callout_chip_w(probe, compact_budget_text[i],
                                                             compact_beside(compact_budget_text[i]))
                                    : 0;
        if (is_heater(chip)) {
            const ChipContent row = heater(chip, false, false);
            laid_out_.row[i] = row;
            const std::string row_budget =
                heater_budget_text(chip == PrintStatusChip::Nozzle ? badge : "", false);
            const int plain_icons = icons[i] - heater_status_px(m);
            part.w_row = part.active ? m.chip_w(icons[i], row.text) : 0;
            part.w_row_plain = part.active ? m.chip_w(plain_icons, row.text) : 0;
            part.w_row_budget = part.in_budget ? m.chip_w(icons[i], row_budget) : 0;
            part.w_row_plain_budget = part.in_budget ? m.chip_w(plain_icons, row_budget) : 0;
        }
        if (const int lines = text_line_count(budget_text[i]); lines > 1) {
            part.h = m.chip_h_for(budget_text[i]);
            part.h_compact = compact_callout_chip_h(
                probe, contents[index_of(PrintStatusChip::Light)].shown, lines);
        }
        parts.chips.push_back(part);
    }
    const std::string th_text = toolhead_text(contents[index_of(PrintStatusChip::Nozzle)].text);
    if (lv_obj_t* th_obj = w.toolhead) {
        CalloutPresenter::Chip th;
        th.kind = CalloutKind::Toolhead;
        th.chip = th_obj;
        th.icons_compact = heater_status_px(m);
        th.w_compact = compact_callout_chip_w(probe, th_text, th.icons_compact);
        parts.toolhead = th;
    }

    CalloutPresenter::Config cfg;
    cfg.chip_h = m.chip_h;
    cfg.compact_chip_h =
        compact_callout_chip_h(probe, contents[index_of(PrintStatusChip::Light)].shown);
    cfg.gap = theme_manager_get_spacing("space_xs");
    cfg.min_line = theme_manager_get_spacing("space_md");
    cfg.leader_min_distance = theme_manager_get_spacing("space_lg");
    // Portrait at the two smallest breakpoints offers the chips a row under
    // both tiles, which keeps the printer picture clean of them. The row and
    // layer are handed over whenever they exist, so a resize that withdraws
    // the offer brings the chips back to the picture.
    parts.row = w.row;
    parts.layer = w.layer;
    cfg.offer_row = row_below_offered();
    if (parts.row && lv_obj_get_parent(parts.row)) {
        cfg.row_gap = lv_obj_get_style_pad_row(lv_obj_get_parent(parts.row), LV_PART_MAIN);
    }

    laid_out_.valid = true;
    laid_out_.probe = probe;
    laid_out_.parts = std::move(parts);
    laid_out_.cfg = cfg;
    laid_out_.image = image;
    laid_out_.contents = contents;
    laid_out_.bare = bare;
    const char* language = lv_translation_get_language();
    laid_out_.language = language ? language : "";
    laid_out_.theme_generation = subject_int_or_zero(theme_manager_get_changed_subject());
    ++layout_count_;
    place_and_publish(th_text);
}

int PrintStatusTiles::needed_width(size_t i, const CalloutPresenter::Chip& part) const {
    const auto chip = static_cast<PrintStatusChip>(i);
    const CalloutLayout& out = last_layout_;
    if (callout_mode_is_compact(out.mode)) {
        return part.w_compact;
    }
    if (out.mode == CalloutMode::RowBelow && is_heater(chip)) {
        return out.row_plain ? part.w_row_plain : part.w_row;
    }
    return out.unlabeled && is_fan(chip) ? part.w_full_unlabeled : part.w_full;
}

int PrintStatusTiles::max_accel() const {
    return subject_int_or_zero(printer_state_.motion_state().get_max_accel_subject());
}

CalloutPresenter::Parts PrintStatusTiles::parts_with_accel_line() const {
    const LaidOut& lo = laid_out_;
    CalloutPresenter::Parts parts = lo.parts;
    const size_t i = index_of(PrintStatusChip::SpeedFlow);
    CalloutPresenter::Chip& part = parts.chips[i];
    const CalloutChipMetrics m = measure_callout_chip(lo.probe);
    // Sized for the widest limit, so a new one never needs another placement.
    const std::string line = "\n" + helix::tune::accel_limit_text(99999);
    const std::string budget = speed_flow_budget_chip().text + line;
    part.w_budget = m.chip_w(part.icons, budget);
    part.w_full = m.chip_w(part.icons, lo.contents[i].text + line);
    part.w_compact_budget = compact_callout_chip_w(lo.probe, budget, 0);
    part.w_compact = compact_callout_chip_w(lo.probe, lo.bare[i].text + line, part.icons_compact);
    part.h = m.chip_h_for(budget);
    part.h_compact = compact_callout_chip_h(
        lo.probe, lo.contents[index_of(PrintStatusChip::Light)].shown, text_line_count(budget));
    return parts;
}

void PrintStatusTiles::place_and_publish(const std::string& th_text) {
    LaidOut& lo = laid_out_;
    lo.accel_known = max_accel() > 0;
    accel_line_ = false;
    CalloutPresenter::Parts tall;
    if (lo.accel_known && lo.contents[index_of(PrintStatusChip::SpeedFlow)].shown) {
        tall = parts_with_accel_line();
        accel_line_ = presenter_.can_grow(lo.parts, tall, CalloutKind::SpeedFlow, lo.image.regions,
                                          lo.image.natural_w, lo.image.natural_h, lo.cfg);
    }
    const CalloutPresenter::Parts& parts = accel_line_ ? tall : lo.parts;
    last_layout_ =
        presenter_.apply(parts, lo.image.regions, lo.image.natural_w, lo.image.natural_h, lo.cfg);
    // After the layout sized the picture, so the copy is cut for its rect.
    exact_image_.apply(lo.image.path);
    for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
        lo.fit_w[i] = needed_width(i, parts.chips[i]);
    }
    lo.toolhead_fit_w = lo.parts.toolhead ? lo.parts.toolhead->w_compact : 0;
    publish_chips(th_text);

    if (last_layout_.mode != last_mode_) {
        // Heater duty was sized for the previous mode.
        last_mode_ = last_layout_.mode;
        request_update();
    }
}

void PrintStatusTiles::publish_chips(const std::string& th_text) {
    const LaidOut& lo = laid_out_;
    const CalloutLayout& out = last_layout_;

    const bool glows = lo.image.regions && lined_or_pinned(out.mode);
    for (size_t i = 0; i < kPrintStatusChipCount; ++i) {
        const auto chip = static_cast<PrintStatusChip>(i);
        const CalloutKind kind = kChips[i].kind;
        const bool dropped =
            std::find(out.dropped.begin(), out.dropped.end(), kind) != out.dropped.end();
        bool line = false;
        for (const auto& c : out.chips) {
            if (c.kind == kind) {
                line = c.has_line;
            }
        }
        ChipContent shown = out.mode == CalloutMode::RowBelow && is_heater(chip) ? lo.row[i]
                            : out.unlabeled && is_fan(chip)                      ? lo.bare[i]
                                                                                 : lo.contents[i];
        // A plain row leaves the status glyph off; state 0 hides it.
        if (out.mode == CalloutMode::RowBelow && out.row_plain && is_heater(chip)) {
            shown.status_state = 0;
        }
        // A warm chamber's glow covers the same windows as the light's, and heat wins.
        const bool yields = chip == PrintStatusChip::Light &&
                            light_glow_yields(lo.contents[index_of(PrintStatusChip::Chamber)]);
        const bool glow = glows && shown.glow && !yields;
        if (chip == PrintStatusChip::SpeedFlow && accel_line_) {
            shown.text += "\n" + helix::tune::accel_limit_text(max_accel());
        }
        publish(chip, shown, shown.shown && !dropped, glow, line);
        if (chip == PrintStatusChip::Bed || chip == PrintStatusChip::Chamber) {
            ui::heat_glow_update_pulse(lo.parts.chips[i].glow, shown.heat, glow);
        }
    }
    set_string(&toolhead_text_, toolhead_text_buf_, sizeof(toolhead_text_buf_), th_text);
    set_int(&toolhead_merged_, out.toolhead_merged ? 1 : 0);
    set_int(&callout_mode_, static_cast<int>(out.mode));
}

std::string PrintStatusTiles::toolhead_text(const std::string& nozzle_text) {
    const std::string fan_pct =
        std::to_string(subject_int_or_zero(
            part_fan_.empty() ? nullptr
                              : printer_state_.fan_state().get_fan_speed_subject(part_fan_))) +
        "%";
    return toolhead_chip_text(nozzle_text, fan_pct);
}

void PrintStatusTiles::update_values(unsigned pass) {
    const char* language = lv_translation_get_language();
    if (!laid_out_.valid || laid_out_.language != (language ? language : "") ||
        laid_out_.theme_generation != subject_int_or_zero(theme_manager_get_changed_subject())) {
        update_now();
        return;
    }
    const CalloutChipMetrics m = measure_callout_chip(laid_out_.probe);
    bool place = false;
    // Takes a chip's new content into the layout input, and notes whether the chip can
    // stay where it is.
    const auto take = [&](PrintStatusChip c, const ChipContent& shown, const ChipContent& bare) {
        const size_t i = index_of(c);
        const ChipContent& was = laid_out_.contents[i];
        place = place || shown.shown != was.shown || shown.expendable != was.expendable ||
                (shown.glow != 0) != (was.glow != 0);
        CalloutPresenter::Chip& part = laid_out_.parts.chips[i];
        const int icons = chip_icons_px(m, i);
        part.active = shown.shown;
        part.expendable = shown.expendable;
        part.glowing = shown.glow;
        part.w_full = part.active ? m.chip_w(icons, shown.text) : 0;
        part.w_compact =
            part.active ? compact_callout_chip_w(laid_out_.probe, bare.text, part.icons_compact)
                        : 0;
        if (is_fan(c)) {
            part.w_full_unlabeled = part.active ? m.chip_w(icons, bare.text) : 0;
        }
        if (is_heater(c)) {
            laid_out_.row[i] = heater(c, false, false);
            const std::string& row = laid_out_.row[i].text;
            part.w_row = part.active ? m.chip_w(icons, row) : 0;
            part.w_row_plain = part.active ? m.chip_w(icons - heater_status_px(m), row) : 0;
        }
        laid_out_.contents[i] = shown;
        laid_out_.bare[i] = bare;
        const int need = needed_width(i, part);
        const bool dropped = std::find(last_layout_.dropped.begin(), last_layout_.dropped.end(),
                                       kChips[i].kind) != last_layout_.dropped.end();
        // A chip left off may fit once it narrows.
        place = place || need > laid_out_.fit_w[i] || (dropped && need < laid_out_.fit_w[i]);
    };

    if (pass & kHeaterPass) {
        for (auto c : {PrintStatusChip::Nozzle, PrintStatusChip::Bed, PrintStatusChip::Chamber}) {
            const size_t i = index_of(c);
            const ChipContent plain = heater(c, false);
            // heater_shown() returns one of its arguments, so both outlive `shown`.
            const ChipContent with_power = heater(c, true);
            take(c,
                 heater_shown(plain, with_power, m, chip_icons_px(m, i), laid_out_.column_w,
                              last_mode_),
                 plain);
        }
        if (others_shown_) {
            const size_t i = index_of(PrintStatusChip::OtherTools);
            const int icons = chip_icons_px(m, i);
            const ChipContent others = other_tools_chip(
                other_tool_readings(),
                [&](const std::string& t) { return m.chip_w(icons, t) <= laid_out_.column_w; },
                !callout_mode_is_compact(last_mode_));
            // What stands beside its compact text depends on whether it has any.
            if (others.shown != laid_out_.contents[i].shown) {
                update_now();
                return;
            }
            take(PrintStatusChip::OtherTools, others, others);
        }
    }
    if (pass & kValuePass) {
        for (auto c :
             {PrintStatusChip::PartFan, PrintStatusChip::HotendFan, PrintStatusChip::AuxFan}) {
            take(c, fan(c, true), fan(c, false));
        }
        const ChipContent rates = speed_flow();
        take(PrintStatusChip::SpeedFlow, rates, rates);
        place = place || (max_accel() > 0) != laid_out_.accel_known;
    }

    const std::string th_text =
        toolhead_text(laid_out_.contents[index_of(PrintStatusChip::Nozzle)].text);
    if (laid_out_.parts.toolhead) {
        const int need = compact_callout_chip_w(laid_out_.probe, th_text, heater_status_px(m));
        laid_out_.parts.toolhead->w_compact = need;
        place = place || (last_layout_.toolhead_merged && need > laid_out_.toolhead_fit_w);
    }
    if (place) {
        place_and_publish(th_text);
    } else {
        publish_chips(th_text);
    }
}

void PrintStatusTiles::refresh_checklist() {
    if (!subjects_ready_ || !showing()) {
        return;
    }
    std::vector<PreprintStepRow> rows;
    if (checklist_source_) {
        if (auto in = checklist_source_()) {
            rows = build_preprint_checklist(*in);
        }
    }
    const size_t count = std::min(rows.size(), kPreprintChecklistMaxRows);
    for (size_t i = 0; i < kPreprintChecklistMaxRows; ++i) {
        StepSubjects& s = steps_[i];
        if (i < count) {
            set_string(&s.name, s.name_buf, sizeof(s.name_buf),
                       print_start_phase_step_label(rows[i].phase));
            set_string(&s.time, s.time_buf, sizeof(s.time_buf), step_time(rows[i]));
            set_int(&s.status, static_cast<int>(rows[i].status));
        } else {
            set_string(&s.name, s.name_buf, sizeof(s.name_buf), "");
            set_string(&s.time, s.time_buf, sizeof(s.time_buf), "");
            set_int(&s.status, static_cast<int>(PreprintStepStatus::Upcoming));
        }
    }
    set_int(&step_count_, static_cast<int>(count));

    const PreprintStepPosition pos = preprint_step_position(rows);
    std::string position, name, time;
    current_step_ = PrintStartPhase::IDLE;
    if (pos.index > 0) {
        position = fmt::format(lv_tr("Step {} of {}"), pos.index, pos.count);
        const PreprintStepRow& current = rows[static_cast<size_t>(pos.index - 1)];
        current_step_ = current.phase;
        name = print_start_phase_step_label(current.phase);
        time = step_time(current);
    }
    set_string(&step_position_text_, step_position_buf_, sizeof(step_position_buf_), position);
    set_string(&step_current_name_, step_current_name_buf_, sizeof(step_current_name_buf_), name);
    set_string(&step_current_time_, step_current_time_buf_, sizeof(step_current_time_buf_), time);
    update_step_message();
}

void PrintStatusTiles::update_step_message() {
    auto& print = printer_state_.print_state();
    const bool shown =
        lv_subject_get_int(print.get_preparing_message_visible_subject()) != 0 &&
        !print_start_message_repeats_step(
            lv_subject_get_string(print.get_display_message_subject()), current_step_);
    set_int(&step_message_, shown ? 1 : 0);
}

} // namespace helix::ui
