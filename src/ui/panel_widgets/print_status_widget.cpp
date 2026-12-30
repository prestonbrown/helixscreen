// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_status_widget.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_nav.h"
#include "ui_overlay_temp_graph.h"
#include "ui_panel_print_select.h"
#include "ui_panel_print_status.h"
#include "ui_pause_markers.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "core/gcode_filename.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "display_format.h"
#include "filament_op_execute.h"
#include "filament_op_router.h"
#include "filament_sensor_manager.h"
#include "format_utils.h"
#include "grid_layout.h"
#include "helix_fs.h"
#include "job_queue_state.h"
#include "lvgl.h"
#include "moonraker_api.h"
#include "observe_language.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "pre_start_exclude.h"
#include "print_activity.h"
#include "print_history_manager.h"
#include "print_status_model.h"
#include "printer_event_journal.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "src/ui/panel_widgets/files_widget.h"
#include "src/ui/panel_widgets/print_stats_model.h"
#include "subject_managed_panel.h"
#include "system/subject_registry.h"
#include "text_measure.h"
#include "theme_manager.h"
#include "thumbnail_cache.h"
#include "thumbnail_load_context.h"
#include "thumbnail_processor.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>

namespace {
void open_temp_graph_for(lv_event_t* e, TempGraphOverlay::Mode mode);
} // namespace

namespace helix {
void register_print_status_widget() {
    register_widget_subjects("print_status", print_status_model_init_subjects);
    register_widget_factory("print_status", [](const std::string& instance_id) {
        return std::make_unique<PrintStatusWidget>(instance_id);
    });

    // Registered at startup, before any XML is parsed. The idle tip's tap too.
    TipLine::register_xml_callbacks();
    register_xml_callbacks({
        {"print_card_clicked_cb", PrintStatusWidget::print_card_clicked_cb},
        {"library_files_cb", PrintStatusWidget::print_files_cb},
        // The control row's Skip: the print's objects map on the Print Status screen.
        {"on_print_control_skip",
         [](lv_event_t*) {
             if (!PrintStatusPanel::push_overlay_with_exclude_map(lv_screen_active()))
                 spdlog::error("[PrintStatusWidget] Failed to open the exclude map");
         }},
        {"library_last_cb", PrintStatusWidget::reprint_cb},
        {"on_print_status_nozzle_temp_clicked",
         [](lv_event_t* e) { open_temp_graph_for(e, TempGraphOverlay::Mode::Nozzle); }},
        {"on_print_status_bed_temp_clicked",
         [](lv_event_t* e) { open_temp_graph_for(e, TempGraphOverlay::Mode::Bed); }},
        {"on_print_status_chamber_temp_clicked",
         [](lv_event_t* e) { open_temp_graph_for(e, TempGraphOverlay::Mode::Chamber); }},
    });
}

PrintStatusTileParts measure_print_status_tile_parts() {
    using ui::measure_text_px;
    const lv_font_t* heading = theme_manager_get_font("font_heading");
    const lv_font_t* body = theme_manager_get_font("font_body");
    const lv_font_t* small = theme_manager_get_font("font_small");
    const int heading_h = line_px(heading);
    const int body_h = line_px(body);
    const int small_h = line_px(small);
    const int icon_xs = line_px(theme_manager_get_font("icon_font_xs"));
    const int icon_sm = line_px(theme_manager_get_font("icon_font_sm"));
    const int xxs = theme_manager_get_spacing("space_xxs");
    const int xs = theme_manager_get_spacing("space_xs");
    const int sm = theme_manager_get_spacing("space_sm");
    const int btn = theme_manager_get_spacing("button_height_sm");
    const int bar = theme_manager_get_spacing("progress_bar_height");
    const int name_w = measure_text_px("88…", body);
    const int chrome = button_label_chrome_w();

    PrintStatusTileParts p;
    // Printing: "100%", the clock and "88h 88m" on one line; a Cell adds the name
    // above and the bar below.
    const int progress_w =
        measure_text_px("100%", heading) + 2 * xs + icon_xs + measure_text_px("88h 88m", body);
    p.active.glance = rung_box(progress_w, heading_h);
    // The name row also holds the Paused badge, a pill a little taller than small text,
    // and the chevron that says a tap opens more.
    const lv_font_t* badge_icon = lv_xml_get_font(nullptr, "mdi_icons_16");
    const int badge_h = std::max(small_h, badge_icon ? line_px(badge_icon) : small_h) + 2 * xxs;
    const int name_row_h = std::max({body_h, badge_h, icon_sm});
    const int name_row_w = name_w + xs + icon_sm;
    p.active.cell =
        rung_box(std::max(progress_w, name_row_w), name_row_h + xxs + heading_h + xxs + bar);

    // Preparing: the phase bar and its status line take the progress line's and the
    // bar's place. The phase message and time left share a line and wrap to a second
    // where the width runs out, so both lines are counted.
    const int preparing_h = bar + xs + small_h + xs + small_h;
    p.preparing.glance = rung_box(progress_w, preparing_h);
    p.preparing.cell = rung_box(std::max(progress_w, name_row_w), name_row_h + xxs + preparing_h);
    // The finish time alone; the layer count after it truncates.
    p.active_detail = {measure_text_px(fmt::format(lv_tr("Done {}"), "88:88 PM") + " +8", small),
                       small_h + xxs};
    // Pause, Stop and, for a print with objects to skip, Skip: equal buttons a
    // space_sm apart, each as wide as the widest caption when labelled.
    p.control_button_w = btn;
    p.control_gap = sm;
    p.controls_h = btn + xs;
    const int caption_w =
        std::max({measure_text_px(lv_tr("Resume"), body), measure_text_px(lv_tr("Pause"), body),
                  measure_text_px(lv_tr("Stop"), body), measure_text_px(lv_tr("Skip"), body)});
    p.control_labelled_button_w = icon_sm + xxs + caption_w + 2 * xxs;
    // Wide: the column takes 65% beside a 35% picture, and holds the three buttons
    // icon-only under its lines. Narrower than that, the tile stacks as a Cell.
    const int controls_icon_w = 3 * p.control_button_w + 2 * p.control_gap;
    p.active.wide =
        rung_box((std::max(p.active.cell.w, controls_icon_w) + sm) * 100 / 65, p.active.cell.h);
    p.preparing.wide = rung_box(p.active.wide.w, p.preparing.cell.h);

    // Idle: the buttons are the Glance; a Cell puts the name over them.
    const int icon_buttons_w = 2 * btn + xs;
    p.idle.glance = rung_box(icon_buttons_w, btn);
    p.idle.cell = rung_box(std::max(icon_buttons_w, name_w), body_h + xs + btn);
    p.idle.wide = rung_box((std::max(icon_buttons_w, name_w) + sm) * 100 / 65, p.idle.cell.h);
    p.idle_detail = {measure_text_px("88…", small), small_h + xxs};
    const int files_w = measure_text_px(lv_tr("Print Files"), body);
    const int reprint_w = measure_text_px(lv_tr("Reprint"), body);
    p.idle_labelled_w = 2 * (icon_sm + xs + std::max(files_w, reprint_w) + chrome) + xs;

    p.up_next = {icon_xs + xs + measure_text_px("88…", small), std::max(icon_xs, small_h) + xs};
    const int reading_w = icon_sm + xs + measure_text_px("888 / 888°C", small);
    p.temps = {3 * reading_w + 2 * sm, std::max(icon_sm, body_h) + xs};
    p.thumb_min_h = 2 * heading_h;
    return p;
}

const char* greeting_for_hour(int hour) {
    if (hour >= 5 && hour < 12)
        return lv_tr("Good morning");
    if (hour >= 12 && hour < 17)
        return lv_tr("Good afternoon");
    return lv_tr("Good evening");
}

} // namespace helix

using namespace helix;

PrintStatusWidget::PrintStatusWidget(const std::string& instance_id)
    : PanelWidget(instance_id), printer_state_(get_printer_state()),
      // The idle tip's line, bound by the tips component inside the idle block.
      tip_line_(instance_subjects().add_string("status_text", 512, ""),
                instance_subjects().add_int("tip_is_featured", 0),
                [this] { record_interaction(); }) {
    // The greeting follows the clock at the tip's pace.
    tip_line_.set_on_rotate([this] { update_greeting(); });
    print_status_model_init_subjects();
    verdict_.rung = SizeRung::Cell;
    // Published before the manager parses the component, which drops a binding
    // whose subject is missing at parse time.
    auto& bag = instance_subjects();
    rung_subject_ = bag.add_int("tile_rung", static_cast<int>(SizeRung::Cell));
    active_subject_ = bag.add_int("tile_active", 0);
    show_thumb_subject_ = bag.add_int("tile_show_thumb", 0);
    show_detail_subject_ = bag.add_int("tile_show_detail", 0);
    show_controls_subject_ = bag.add_int("tile_show_controls", 0);
    labelled_subject_ = bag.add_int("tile_labels", 1);
    show_up_next_subject_ = bag.add_int("tile_show_up_next", 0);
    show_temps_subject_ = bag.add_int("tile_show_temps", 0);
    // The control buttons sit in one row, capped at a button's height.
    bag.add_int("tile_column", 0);
    bag.add_int("tile_fill", 0);
    skip_subject_ = bag.add_int("tile_skip", 0);
    show_tip_subject_ = bag.add_int("tile_show_tip", 0);
    show_greeting_subject_ = bag.add_int("tile_show_greeting", 0);
    greeting_full_subject_ = bag.add_int("tile_greeting_full", 0);
    greeting_subject_ = bag.add_string("greeting", 64, "");
    lifetime_subject_ = bag.add_string("lifetime", 64, "");
}

PrintStatusWidget::~PrintStatusWidget() {
    detach();
}

void PrintStatusWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    using helix::ui::Dispatch;
    using helix::ui::observe;
    using helix::ui::observe_print_lifecycle;

    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;
    install_delete_hook(widget_obj);
    if (lv_obj_t* tip = lv_obj_find_by_name(widget_obj, "ps_idle_tip"))
        tip_line_.attach(tip);

    print_state_observer_ = observe_print_lifecycle<PrintStatusWidget>(
        printer_state_.print_state().get_print_lifecycle_subject(), this,
        [](PrintStatusWidget* self, PrintState state) {
            if (self->widget_obj_)
                self->on_print_state_changed(state);
        },
        printer_state_.get_subjects_lifetime());

    // Immediate: the handler only schedules the next-tick apply, which reads the
    // thumbnail current then.
    print_thumbnail_path_observer_ = observe<const char*>(
        printer_state_.print_state().get_print_thumbnail_path_subject(), this,
        [](PrintStatusWidget* self, const char* /*path*/) {
            if (self->widget_obj_)
                self->defer_apply_active_thumbnail();
        },
        printer_state_.get_subjects_lifetime(), Dispatch::Immediate);

#if defined(HELIX_PLATFORM_ESP32)
    // ESP32 has no disk thumbnail cache: the image arrives as a PSRAM buffer, and
    // ActivePrintMediaManager bumps this counter when it installs or clears one.
    print_psram_thumb_observer_ = observe<int>(
        printer_state_.print_state().get_print_psram_thumb_gen_subject(), this,
        [](PrintStatusWidget* self, int /*gen*/) {
            if (!self->widget_obj_)
                return;
            self->defer_apply_active_thumbnail();
            // The thumbnail can land after the tile went idle for a finished
            // print; the idle thumbs show it only through a fresh resolve.
            if (!self->is_active_)
                self->defer_reset_print_card_to_idle();
        },
        printer_state_.get_subjects_lifetime(), Dispatch::Immediate);
#endif

    // The preparing block replaces the progress line, and the queue adds a row:
    // both change what fits.
    start_phase_observer_ = observe<int>(
        printer_state_.print_state().get_print_start_phase_subject(), this,
        [](PrintStatusWidget* self, int) { self->schedule_refresh(); },
        printer_state_.get_subjects_lifetime());
    if (auto* jq_count = lv_xml_get_subject(nullptr, "job_queue_count")) {
        auto* jqs = get_job_queue_state();
        job_queue_count_observer_ = observe<int>(
            jq_count, this, [](PrintStatusWidget* self, int) { self->schedule_refresh(); },
            jqs ? jqs->get_subjects_lifetime() : SubjectLifetime{});
    }
    // Skip joins the button row once the print reports objects to skip.
    auto& objects = printer_state_.excluded_objects_state();
    objects_observer_ = observe<int>(
        objects.get_defined_objects_version_subject(), this,
        [](PrintStatusWidget* self, int) { self->schedule_refresh(); },
        objects.get_subjects_lifetime());
    language_observer_ = helix::ui::observe_language_change(this, [](PrintStatusWidget* self) {
        update_idle_text();
        self->schedule_refresh();
    });

    auto& fsm = helix::FilamentSensorManager::instance();
    filament_runout_observer_ = observe<int>(
        fsm.get_any_runout_subject(), this,
        [](PrintStatusWidget* self, int any_runout) {
            if (!self->widget_obj_)
                return;
            spdlog::debug("[PrintStatusWidget] Filament runout subject changed: {}", any_runout);
            if (any_runout == 1) {
                self->check_and_show_idle_runout_modal();
            } else {
                self->runout_modal_shown_ = false;
            }
        },
        fsm.subjects_lifetime());

    // History names the idle print and its picture. Deferred through the token:
    // PrintHistoryManager notifies on the main thread today, and the defer keeps
    // a background caller safe.
    auto token = lifetime_.token();
    history_changed_cb_ = [this, token]() {
        token.defer("PrintStatusWidget::on_history_changed", [this]() {
            if (!widget_obj_)
                return;
            update_idle_text();
            if (!job_holds_machine(printer_state_.print_state().get_print_lifecycle())) {
                // Deferred: this body runs inside UpdateQueue::process_pending,
                // and a synchronous lv_image_set_src can reach a page grid
                // populate_page is mid-rebuilding.
                defer_reset_print_card_to_idle();
            }
        });
    };
    if (auto* hm = get_print_history_manager()) {
        hm->add_observer(&history_changed_cb_);
        // ensure_loaded(), not fetch(): the response already in flight serves
        // the observer just registered, and fetch() would queue a second one.
        hm->ensure_loaded(HistoryScope::RECENT);
    }
    // The widget may attach before the connection is up.
    connection_observer_ = observe<int>(
        printer_state_.network_state().get_printer_connection_state_subject(), this,
        [](PrintStatusWidget* /*self*/, int state) {
            if (state == static_cast<int>(ConnectionState::CONNECTED)) {
                if (auto* hm = get_print_history_manager())
                    hm->ensure_loaded(HistoryScope::RECENT);
            }
        },
        printer_state_.get_subjects_lifetime());

    update_idle_text();
    const PrintState state = printer_state_.print_state().get_print_lifecycle();
    is_active_ = job_holds_machine(state);
    // A recycled instance lands on a fresh tree with its last granted size: decide
    // for the state it finds now, then again once the tick settles.
    refresh();
    schedule_refresh();
    if (is_active_) {
        defer_apply_active_thumbnail();
    } else {
        // Deferred: a synchronous reset cascades lv_image_set_src into the page
        // grid populate_page is still building sibling widgets into.
        defer_reset_print_card_to_idle();
    }
    spdlog::debug("[PrintStatusWidget] Attached {} (active={})", id(), is_active_);
}

void PrintStatusWidget::detach() {
    // Invalidate the lifetime guard first, to abort in-flight async fetches.
    lifetime_.invalidate();
    on_screen_ = false;
    sync_idle_tips();
    tip_line_.detach();
    idle_reset_timer_.cancel();
    active_apply_timer_.cancel();
    refresh_timer_.cancel();
    // The next attach may bring fresh XML thumbs that show nothing of this.
    shown_idle_thumb_ = {};

    if (auto* hm = get_print_history_manager())
        hm->remove_observer(&history_changed_cb_);

    print_state_observer_.reset();
    print_thumbnail_path_observer_.reset();
    start_phase_observer_.reset();
    job_queue_count_observer_.reset();
    objects_observer_.reset();
    language_observer_.reset();
    filament_runout_observer_.reset();
    connection_observer_.reset();
    nozzle_icon_binder_.unbind();
    bed_icon_binder_.unbind();
    chamber_icon_binder_.unbind();
    wired_temps_.reset();
    wired_bar_.reset();
#if defined(HELIX_PLATFORM_ESP32)
    print_psram_thumb_observer_.reset();
    // Instances are recycled, so the lv_image outlives this detach, and for a
    // variable source lv_image stores the raw pointer. Ours can be the last
    // reference.
    if (esp_thumbnail_)
        unpoint_thumbs_from(esp_thumbnail_->dsc());
    esp_thumbnail_.reset();
#endif
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void PrintStatusWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event: expire the tokens, stop the ticks and drop
    // the tree pointers only. A handler already queued would otherwise write
    // into the freed tree.
    lifetime_.invalidate();
    idle_reset_timer_.cancel();
    active_apply_timer_.cancel();
    refresh_timer_.cancel();
    on_screen_ = false;
    sync_idle_tips();
    tip_line_.detach();
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void PrintStatusWidget::on_activate() {
    // Each return to the dashboard re-resolves the idle thumbnail. That is the
    // retry for a refetch that failed while it was away, and the probe counts as
    // a use, which keeps the render ahead of the file grid's in the cache's
    // eviction order. Once per activation, so a failing printer costs one
    // request per visit, not a loop.
    if (widget_obj_ && !job_holds_machine(printer_state_.print_state().get_print_lifecycle()))
        defer_reset_print_card_to_idle();
    on_screen_ = widget_obj_ != nullptr;
    sync_icon_pulses();
    sync_idle_tips();
    schedule_refresh();
}

void PrintStatusWidget::sync_icon_pulses() {
    nozzle_icon_binder_.set_on_screen(on_screen_);
    bed_icon_binder_.set_on_screen(on_screen_);
    chamber_icon_binder_.set_on_screen(on_screen_);
}

void PrintStatusWidget::on_deactivate() {
    on_screen_ = false;
    sync_icon_pulses();
    sync_idle_tips();
}

void PrintStatusWidget::set_config(const nlohmann::json& config) {
    idle_tips_ = !(config.is_object() && config.contains(kConfigIdleTips) &&
                   config[kConfigIdleTips].is_boolean() && !config[kConfigIdleTips].get<bool>());
}

bool PrintStatusWidget::on_edit_configure() {
    idle_tips_ = !idle_tips_;
    nlohmann::json config = nlohmann::json::object();
    config[kConfigIdleTips] = idle_tips_;
    save_widget_config(config);
    spdlog::info("[PrintStatusWidget] Idle tips {}", idle_tips_ ? "on" : "off");
    ToastManager::instance().show(ToastSeverity::INFO, idle_tips_
                                                           ? lv_tr("Tips show while idle")
                                                           : lv_tr("Tips hidden while idle"));
    return true;
}

void PrintStatusWidget::sync_idle_tips() {
    const bool want = on_screen_ && widget_obj_ && idle_tips_ && !is_active_;
    if (want == tips_running_)
        return;
    tips_running_ = want;
    if (want) {
        print_stats_model::hold();
        const auto token = lifetime_.token();
        totals_listener_ = [this, token]() {
            if (token.expired())
                return;
            update_greeting();
            schedule_refresh();
        };
        print_stats_model::add_listener(&totals_listener_);
        print_stats_model::fetch_lifetime_totals();
        tip_line_.start();
        update_greeting();
    } else {
        tip_line_.stop();
        print_stats_model::remove_listener(&totals_listener_);
        totals_listener_ = nullptr;
        print_stats_model::release();
    }
}

void PrintStatusWidget::update_greeting() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    lv_subject_set_string(greeting_subject_, greeting_for_hour(local.tm_hour));
    const PrintHistoryTotals* totals = print_stats_model::lifetime_totals();
    lv_subject_set_string(lifetime_subject_,
                          totals ? format_lifetime_line(*totals, false).c_str() : "");
}

// Size-dependent layout

PrintStatusWidgetLayoutVerdict PrintStatusWidget::decide(int width_px, int height_px,
                                                         TileState state, bool big_tile, bool skip,
                                                         bool tips) const {
    const ContentChrome chrome = content_padding_or_estimate(root(), "space_sm", "space_sm");
    // The card's border sits inside its box too, and the padding measure leaves it
    // out. Before the tree exists there is no border to read.
    const int border =
        root() ? static_cast<int>(lv_obj_get_style_border_width(root(), LV_PART_MAIN)) : 0;
    const PrintStatusTileParts parts = measure_print_status_tile_parts();
    const bool active = state != TileState::Idle;
    PrintStatusWidgetLayoutInput in;
    in.content_w = width_px - chrome.w - 2 * border;
    in.content_h = height_px - chrome.h - 2 * border;
    in.active = active;
    in.needs = state == TileState::Idle        ? parts.idle
               : state == TileState::Preparing ? parts.preparing
                                               : parts.active;
    in.detail = active ? parts.active_detail : parts.idle_detail;
    // Wide: the picture takes 35% of the row and a gap before the text column.
    in.wide_column_w =
        in.content_w - in.content_w * 35 / 100 - theme_manager_get_spacing("space_sm");
    const int buttons = skip ? 3 : 2;
    const int gaps = (buttons - 1) * parts.control_gap;
    in.controls = {buttons * parts.control_button_w + gaps, parts.controls_h};
    in.controls_labelled_w =
        active ? buttons * parts.control_labelled_button_w + gaps : parts.idle_labelled_w;
    in.up_next = parts.up_next;
    auto* jq_count = lv_xml_get_subject(nullptr, "job_queue_count");
    in.has_up_next = jq_count && lv_subject_get_int(jq_count) > 0;
    in.temps = parts.temps;
    in.big_tile = big_tile;
    in.thumb_min_h = parts.thumb_min_h;
    if (!active && tips) {
        // Measured only where it can show: the tip's width reads every tip title.
        const lv_font_t* body = theme_manager_get_font("font_body");
        const lv_font_t* small = theme_manager_get_font("font_small");
        const int sm = theme_manager_get_spacing("space_sm");
        in.tips = true;
        const int xs = theme_manager_get_spacing("space_xs");
        // Rows sit a space_xs apart in the idle column.
        in.tip = {TipLine::min_width_px(true), 2 * line_px(body) + 2 * sm + xs};
        const char* greeting = lv_subject_get_string(greeting_subject_);
        const char* lifetime = lv_subject_get_string(lifetime_subject_);
        in.greeting = {ui::measure_text_px(greeting, body), line_px(body) + xs};
        // No totals yet: the greeting shows alone.
        in.greeting_full_w = lifetime[0] ? in.greeting.w + sm + ui::measure_text_px(lifetime, small)
                                         : std::numeric_limits<int>::max();
    }
    return decide_print_status_widget_layout(in);
}

void PrintStatusWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    granted_w_ = width_px;
    granted_h_ = height_px;
    big_tile_ = print_status_is_big_tile(colspan, rowspan, GridLayout::TRACKS_PER_CELL);
    refresh();
}

bool PrintStatusWidget::fits_at(int width_px, int height_px) const {
    return decide(width_px, height_px, TileState::Idle, false, false).fits &&
           decide(width_px, height_px, TileState::Printing, false, true).fits &&
           decide(width_px, height_px, TileState::Preparing, false, true).fits;
}

bool PrintStatusWidget::skip_offered() const {
    // Klipper reports objects only from the G-code it prints, never a 3MF.
    return helix::ui::pre_start_exclude_available(
        helix::ui::printer_has_exclude_object(&printer_state_), false,
        printer_state_.excluded_objects_state().get_defined_objects().size());
}

PrintStatusWidget::TileState PrintStatusWidget::tile_state() const {
    if (!is_active_)
        return TileState::Idle;
    const int phase =
        lv_subject_get_int(printer_state_.print_state().get_print_start_phase_subject());
    return phase != 0 ? TileState::Preparing : TileState::Printing;
}

void PrintStatusWidget::schedule_refresh() {
    refresh_timer_.schedule_once([this]() {
        if (widget_obj_)
            refresh();
    });
}

void PrintStatusWidget::refresh() {
    if (granted_w_ > 0 && granted_h_ > 0)
        verdict_ =
            decide(granted_w_, granted_h_, tile_state(), big_tile_, skip_offered(), idle_tips_);
    publish_tile_subjects();
    spdlog::debug("[PrintStatusWidget] {} {}x{} active={} rung={} detail={} controls={} "
                  "labelled={} up_next={} temps={} thumb={}",
                  id(), granted_w_, granted_h_, is_active_, static_cast<int>(verdict_.rung),
                  verdict_.show_detail, verdict_.show_controls, verdict_.controls_labelled,
                  verdict_.show_up_next, verdict_.show_temps, verdict_.show_thumb);
}

void PrintStatusWidget::publish_tile_subjects() {
    using helix::ui::set_int_if_changed;
    set_int_if_changed(rung_subject_, static_cast<int>(verdict_.rung));
    set_int_if_changed(show_thumb_subject_, verdict_.show_thumb ? 1 : 0);
    set_int_if_changed(show_detail_subject_, verdict_.show_detail ? 1 : 0);
    set_int_if_changed(show_controls_subject_, verdict_.show_controls ? 1 : 0);
    set_int_if_changed(labelled_subject_, verdict_.controls_labelled ? 1 : 0);
    set_int_if_changed(show_up_next_subject_, verdict_.show_up_next ? 1 : 0);
    set_int_if_changed(show_temps_subject_, verdict_.show_temps ? 1 : 0);
    set_int_if_changed(skip_subject_, skip_offered() ? 1 : 0);
    set_int_if_changed(show_tip_subject_, verdict_.show_tip ? 1 : 0);
    set_int_if_changed(show_greeting_subject_, verdict_.show_greeting ? 1 : 0);
    set_int_if_changed(greeting_full_subject_, verdict_.greeting_full ? 1 : 0);
    // A row's height includes the gap above it, which the tip does not draw in.
    if (lv_obj_t* tip = root() ? lv_obj_find_by_name(root(), "ps_idle_tip") : nullptr) {
        // DECLARATIVE_OK: measured layout; a tall tile's tip keeps the height the
        // verdict measured for two lines, and otherwise fills what the rows leave.
        const int fixed_h = verdict_.show_tip && verdict_.tall
                                ? verdict_.tip_h - theme_manager_get_spacing("space_xs")
                                : 0;
        lv_obj_set_height(tip, fixed_h);
        lv_obj_set_flex_grow(tip, verdict_.tall ? 0 : 1);
    }
    if (verdict_.show_tip)
        tip_line_.set_box(verdict_.tip_w, verdict_.tip_h - theme_manager_get_spacing("space_xs"),
                          true);
    // Last: it builds or drops the printing branch, which reads the rest.
    set_int_if_changed(active_subject_, is_active_ ? 1 : 0);
    bind_active_branch();
}

void PrintStatusWidget::bind_active_branch() {
    // The printing branch is built and dropped with the state; wire each part once
    // per build.
    lv_obj_t* temps = widget_obj_ ? lv_obj_find_by_name(widget_obj_, "ps_temps") : nullptr;
    if (temps != wired_temps_.get()) {
        wired_temps_ = temps;
        nozzle_icon_binder_.unbind();
        bed_icon_binder_.unbind();
        chamber_icon_binder_.unbind();
        if (temps) {
            nozzle_icon_binder_.bind(temps, printer_state_, helix::HeaterType::Nozzle);
            bed_icon_binder_.bind(temps, printer_state_, helix::HeaterType::Bed);
            chamber_icon_binder_.bind(temps, printer_state_, helix::HeaterType::Chamber);
            sync_icon_pulses();
        }
    }
    // Scheduled-pause ticks on the bar; its fill stays on the XML binding.
    lv_obj_t* bar = widget_obj_ ? lv_obj_find_by_name(widget_obj_, "ps_progress_bar") : nullptr;
    if (bar != wired_bar_.get()) {
        wired_bar_ = bar;
        helix::ui::attach_bar_pause_markers(bar, printer_state_);
    }
}

void PrintStatusWidget::on_print_state_changed(PrintState state) {
    // job_holds_machine(), not the wire: during a host-side pre-print block the
    // printer still reports standby while the machine homes and probes.
    is_active_ = job_holds_machine(state);
    sync_idle_tips();
    refresh();
    if (is_active_) {
        defer_apply_active_thumbnail();
    } else {
        // Deferred: this observer fires inside UpdateQueue::process_pending.
        defer_reset_print_card_to_idle();
    }
}

void PrintStatusWidget::update_idle_text() {
    auto* hm = get_print_history_manager();
    // The tile offers a reprint, so it describes the newest print that can still
    // be reprinted: a history entry whose file was deleted is not it, and with
    // none left the tile reads as never-printed.
    const PrintHistoryJob* newest = hm ? hm->get_newest_existing_job() : nullptr;
    if (!newest) {
        print_status_model_set_idle_text("", lv_tr("No prints yet"), false);
        return;
    }
    const LastPrintText text = describe_last_print(*newest, wall_now_s());
    const std::string detail =
        text.meta.empty() ? text.when : fmt::format("{} · {}", text.when, text.meta);
    print_status_model_set_idle_text(text.filename.c_str(), detail.c_str(), true);
}

// Taps

void PrintStatusWidget::print_card_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusWidget] print_card_clicked_cb");
    // LVGL skips a disabled object only when the finger lands on it; a tap that
    // bubbles up from a child (the home grid makes every child bubble) arrives anyway.
    if (lv_obj_has_state(static_cast<lv_obj_t*>(lv_event_get_current_target(e)),
                         LV_STATE_DISABLED)) {
        return;
    }
    if (auto* self = panel_widget_from_event<PrintStatusWidget>(e)) {
        self->record_interaction();
        self->handle_print_card_clicked();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PrintStatusWidget::print_files_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusWidget] print_files_cb");
    lv_event_stop_bubbling(e);
    if (auto* self = panel_widget_from_event<PrintStatusWidget>(e)) {
        self->record_interaction();
        self->handle_print_files();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PrintStatusWidget::reprint_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusWidget] reprint_cb");
    lv_event_stop_bubbling(e);
    if (auto* self = panel_widget_from_event<PrintStatusWidget>(e)) {
        self->record_interaction();
        self->handle_reprint();
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PrintStatusWidget::handle_print_card_clicked() {
    // Startup grace period: reject phantom clicks during early boot
    auto elapsed = std::chrono::steady_clock::now() - app_constants::startup::kProcessStartTime;
    if (elapsed < app_constants::startup::kPrintStartGracePeriod) {
        spdlog::warn("[PrintStatusWidget] Rejected tile tap during startup grace period");
        return;
    }
    if (!printer_state_.print_state().can_start_new_print()) {
        spdlog::info("[PrintStatusWidget] Tile tapped - showing print status");
        if (!PrintStatusPanel::push_overlay(parent_screen_))
            spdlog::error("[PrintStatusWidget] Failed to push print status overlay");
    } else {
        handle_print_files();
    }
}

void PrintStatusWidget::handle_print_files() {
    spdlog::info("[PrintStatusWidget] Print Files");
    open_print_files();
}

void PrintStatusWidget::handle_reprint() {
    auto* history = get_print_history_manager();
    const PrintHistoryJob* last_job = history && history->is_loaded(HistoryScope::RECENT)
                                          ? history->get_newest_existing_job()
                                          : nullptr;
    if (!last_job) {
        spdlog::info("[PrintStatusWidget] Reprint: no reprintable print in history");
        return;
    }
    spdlog::info("[PrintStatusWidget] Reprint -> {}", last_job->filename);
    helix::nav::set_active(PanelId::PrintSelect);
    if (auto* panel = get_print_select_panel(printer_state_, get_moonraker_api())) {
        panel->set_return_to_home_on_close();
        if (!panel->select_file_by_name(last_job->filename))
            panel->set_pending_file_selection(last_job->filename);
    }
}

// Pictures

void PrintStatusWidget::idle_thumb_box(int& w, int& h) const {
    w = 0;
    h = 0;
    if (!widget_obj_)
        return;
    for (const char* name : {"ps_idle_thumb_top", "ps_idle_thumb_side"}) {
        if (lv_obj_t* img = lv_obj_find_by_name(widget_obj_, name)) {
            w = std::max<int>(w, lv_obj_get_width(img));
            h = std::max<int>(h, lv_obj_get_height(img));
        }
    }
}

std::vector<lv_obj_t*> PrintStatusWidget::active_thumbs() const {
    std::vector<lv_obj_t*> out;
    if (!widget_obj_)
        return out;
    for (const char* name : {"ps_active_thumb_top", "ps_active_thumb_side"}) {
        if (lv_obj_t* img = lv_obj_find_by_name(widget_obj_, name))
            out.push_back(img);
    }
    return out;
}

std::vector<lv_obj_t*> PrintStatusWidget::idle_thumbs() const {
    std::vector<lv_obj_t*> out;
    if (!widget_obj_)
        return out;
    for (const char* name : {"ps_idle_thumb_top", "ps_idle_thumb_side"}) {
        if (lv_obj_t* img = lv_obj_find_by_name(widget_obj_, name))
            out.push_back(img);
    }
    return out;
}

#if defined(HELIX_PLATFORM_ESP32)
void PrintStatusWidget::apply_esp_psram_thumbnail() {
    const std::vector<lv_obj_t*> thumbs = active_thumbs();
    if (thumbs.empty())
        return;
    auto thumb = printer_state_.print_state().get_print_psram_thumbnail();
    if (!thumb)
        return;
    // `previous` keeps the outgoing buffer alive until the widgets stop pointing
    // at it; both releases happen here, on the main thread, which
    // EspPsramThumbnail's destructor requires.
    auto previous = std::move(esp_thumbnail_);
    esp_thumbnail_ = std::move(thumb);
    if (previous && previous != esp_thumbnail_)
        unpoint_thumbs_from(previous->dsc());
    // The XML binds the path, which here is always the placeholder.
    for (auto* img : thumbs)
        lv_image_set_src(img, esp_thumbnail_->dsc());
    spdlog::info("[PrintStatusWidget] Active print PSRAM thumbnail applied");
}

void PrintStatusWidget::unpoint_thumbs_from(const void* dsc) {
    std::vector<lv_obj_t*> thumbs = active_thumbs();
    for (auto* img : idle_thumbs())
        thumbs.push_back(img);
    for (auto* img : thumbs) {
        if (lv_image_get_src(img) == dsc)
            lv_image_set_src(img, helix::PrinterPrintState::no_thumbnail_placeholder());
    }
}

bool PrintStatusWidget::show_finished_print_image() {
    // The active-print media keeps the last print's image until another print
    // starts. The history fetch cannot produce one here: there is no disk cache
    // for it to land in.
    auto* history = get_print_history_manager();
    const PrintHistoryJob* newest = history ? history->get_newest_existing_job() : nullptr;
    const char* raw =
        lv_subject_get_string(printer_state_.print_state().get_print_filename_subject());
    const std::string& identity = printer_state_.print_state().get_effective_print_filename();
    if (!idle_card_shows_active_thumbnail(
            printer_state_.print_state().get_print_lifecycle(),
            newest ? newest->filename : std::string(), raw ? raw : "", identity,
            printer_state_.print_state().get_print_thumbnail_file())) {
        return false;
    }
    auto thumb = printer_state_.print_state().get_print_psram_thumbnail();
    if (!thumb)
        return false;
    if (thumb != esp_thumbnail_) {
        // The idle tile has no active thumbs to apply it through; hold it here.
        auto previous = std::move(esp_thumbnail_);
        esp_thumbnail_ = std::move(thumb);
        if (previous)
            unpoint_thumbs_from(previous->dsc());
    }
    // The idle-thumb subject is a string and cannot carry a descriptor, so the
    // pictures are written directly; set_thumb_on_widgets() writes them back.
    shown_idle_thumb_ = {};
    for (auto* img : idle_thumbs())
        lv_image_set_src(img, esp_thumbnail_->dsc());
    spdlog::debug("[PrintStatusWidget] Idle thumbnail: finished print '{}' (PSRAM)", identity);
    return true;
}
#endif

bool PrintStatusWidget::history_job_is_active_print(const std::string& history_file,
                                                    const std::string& raw_file,
                                                    const std::string& identity_file) {
    return !history_file.empty() && (history_file == raw_file || history_file == identity_file);
}

bool PrintStatusWidget::idle_card_shows_active_thumbnail(PrintState state,
                                                         const std::string& history_file,
                                                         const std::string& raw_file,
                                                         const std::string& identity_file,
                                                         const std::string& thumbnail_file) {
    if (thumbnail_file.empty() || thumbnail_file != identity_file)
        return false;
    return state == PrintState::Complete ||
           history_job_is_active_print(history_file, raw_file, identity_file);
}

std::string PrintStatusWidget::get_last_print_thumbnail_path() const {
    auto* history = get_print_history_manager();
    if (!history)
        return {};
    // A deleted file's thumbnail never 404s: the cache is keyed on the job's
    // relative path and validated against its `modified` stamp, neither of
    // which changes when the gcode is removed. Skipping the job is the only
    // thing that stops the dead file's image being served.
    const PrintHistoryJob* newest = history->get_newest_existing_job();
    if (!newest)
        return {};
    // Sized for the picture as drawn; unmeasured, that is the largest.
    int target_w = 0;
    int target_h = 0;
    idle_thumb_box(target_w, target_h);
    std::string path = helix::select_and_resolve_thumbnail(
        newest->thumbnails, helix::gcode_dir_of(newest->filename), target_w, target_h);
    spdlog::debug("[PrintStatusWidget] Picture {}x{}, selected thumbnail '{}'", target_w, target_h,
                  path);
    return path;
}

time_t PrintStatusWidget::get_last_print_source_modified() const {
    auto* history = get_print_history_manager();
    // The same entry get_last_print_thumbnail_path() picks its key from.
    const PrintHistoryJob* newest = history ? history->get_newest_existing_job() : nullptr;
    return newest ? static_cast<time_t>(newest->modified) : 0;
}

void PrintStatusWidget::defer_reset_print_card_to_idle() {
    // A zero-period timer fires on the next LVGL tick, outside the
    // UpdateQueue::process_pending() batch the callers run in. detach() cancels
    // it, so a recycled instance never sees a tick queued by its previous attach.
    idle_reset_timer_.schedule_once([this]() {
        if (widget_obj_)
            reset_print_card_to_idle();
    });
}

void PrintStatusWidget::defer_apply_active_thumbnail() {
    active_apply_timer_.schedule_once([this]() {
        if (!widget_obj_)
            return;
        // By the time the tick fires, populate_page's safe_clean_children() may
        // have reparented this subtree onto lv_layer_top() to await deletion, and
        // lv_image_set_src would walk condemned sibling grids (#1001).
        if (!helix::ui::is_on_active_screen(widget_obj_)) {
            spdlog::debug("[PrintStatusWidget] Skip active thumbnail: off active screen");
            return;
        }
        apply_active_thumbnail();
    });
}

void PrintStatusWidget::apply_active_thumbnail() {
#if defined(HELIX_PLATFORM_ESP32)
    // ESP32 publishes only the placeholder as a path; a loaded image is the
    // PSRAM buffer.
    if (printer_state_.print_state().get_print_psram_thumbnail()) {
        apply_esp_psram_thumbnail();
        return;
    }
    // Cleared for a new file or a cleared print: holding the old buffer keeps
    // PSRAM the next file's decode needs.
    if (esp_thumbnail_) {
        unpoint_thumbs_from(esp_thumbnail_->dsc());
        esp_thumbnail_.reset();
    }
#endif
    // No empty-path branch: ActivePrintMediaManager publishes
    // no_thumbnail_placeholder() when a file has no thumbnail.
    const char* path =
        lv_subject_get_string(printer_state_.print_state().get_print_thumbnail_path_subject());
    for (auto* img : active_thumbs())
        lv_image_set_src(img, path);
}

void PrintStatusWidget::reset_print_card_to_idle() {
    if (!widget_obj_)
        return;
    // Deferral alone is not enough: by the time the tick fires, populate_page's
    // safe_clean_children() may have reparented this subtree onto lv_layer_top()
    // to await deletion, and setting an image there walks condemned sibling
    // grids (#1001).
    if (!helix::ui::is_on_active_screen(widget_obj_)) {
        spdlog::debug("[PrintStatusWidget] Skip idle reset: off active screen (mid-teardown)");
        return;
    }

    // Every idle reset supersedes the thumbnail load still in flight for the
    // previous history head, the cache-hit exit below included.
    auto ctx = ThumbnailLoadContext::create(lifetime_, &idle_thumb_generation_);

#if defined(HELIX_PLATFORM_ESP32)
    // Ahead of the history resolve: history may not be loaded at all.
    if (show_finished_print_image())
        return;
#endif

    std::string thumb_rel_path = get_last_print_thumbnail_path();
    if (thumb_rel_path.empty()) {
        shown_idle_thumb_ = {};
        set_thumb_on_widgets(print_status_model_placeholder_thumb());
        spdlog::debug("[PrintStatusWidget] Idle thumbnail: benchy (no history)");
        return;
    }

    int widget_w = 0;
    int widget_h = 0;
    idle_thumb_box(widget_w, widget_h);
    // One request describes both the synchronous probe and the async fetch, so
    // the two cannot disagree; source_modified applies to both, or a render
    // from a previous slice of the same filename is served indefinitely.
    ThumbnailRequest req;
    req.key = thumb_rel_path;
    req.target = helix::ThumbnailProcessor::get_target_for_resolution(widget_w, widget_h,
                                                                      helix::ThumbnailSize::Detail);
    req.source_modified = get_last_print_source_modified();

    auto cached = get_thumbnail_cache().get_if_cached(req);
    if (!cached.empty()) {
        publish_idle_render(req.key, req.source_modified, cached);
        spdlog::debug("[PrintStatusWidget] Idle thumbnail from cache: {}", cached);
        return;
    }

    // The render on screen stays while the refetch runs only if it is this same
    // render AND its file is still on disk: a missing file draws nothing, which
    // is worse than the placeholder.
    const std::string& shown = shown_idle_thumb_.src;
    const bool same_render = shown_idle_thumb_.key == req.key &&
                             shown_idle_thumb_.source_modified == req.source_modified;
    if (!same_render ||
        !helix::fs::exists(ThumbnailCache::is_lvgl_path(shown) ? shown.substr(2) : shown)) {
        shown_idle_thumb_ = {};
        set_thumb_on_widgets(print_status_model_placeholder_thumb());
    }

    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::debug("[PrintStatusWidget] Idle thumbnail: no API, fetch skipped");
        return;
    }
    req.api = api;
    // fetch() delivers on the main thread and only while ctx is still current,
    // so the callback may touch members directly.
    get_thumbnail_cache().fetch(
        req, ctx,
        [this, key = req.key, stamp = req.source_modified](const std::string& lvgl_path,
                                                           bool /*degraded*/) {
            publish_idle_render(key, stamp, lvgl_path);
            spdlog::debug("[PrintStatusWidget] Idle thumbnail loaded: {}", lvgl_path);
        },
        [](const std::string& error) {
            spdlog::debug("[PrintStatusWidget] Idle thumbnail fetch failed: {}", error);
        });
}

void PrintStatusWidget::publish_idle_render(const std::string& key, time_t source_modified,
                                            const std::string& src) {
    shown_idle_thumb_ = {key, source_modified, src};
    set_thumb_on_widgets(src.c_str());
}

void PrintStatusWidget::set_thumb_on_widgets(const char* src) {
#if defined(HELIX_PLATFORM_ESP32)
    // The subject only notifies on a change, and the pictures may have been
    // written directly (show_finished_print_image) while it held this value.
    for (auto* img : idle_thumbs())
        lv_image_set_src(img, src);
#endif
    print_status_model_set_idle_thumb(src);
}

// Filament runout

void PrintStatusWidget::check_and_show_idle_runout_modal() {
    auto& fsm = helix::FilamentSensorManager::instance();
    if (fsm.is_in_startup_grace_period()) {
        spdlog::debug("[PrintStatusWidget] In startup grace period - skipping runout modal");
        return;
    }

    // Nothing extrudes while the printer is idle, so filament that leaves the
    // sensor in this state was pulled out by whoever is standing at the machine.
    // Announcing it back to them under a warning icon reports a fault that cannot
    // have happened. An empty sensor found on arrival is the case worth raising:
    // that operator may not know, and Load is what they need. The sensor
    // manager remembers the readings, so a card built after the filament was
    // reported (a boot, a reconnect, a rebuilt home panel) tells them apart too.
    // (prestonbrown/helixscreen#1497)
    if (fsm.empty_runout_sensors_were_loaded()) {
        spdlog::debug("[PrintStatusWidget] Filament left the sensor while idle - no dialog");
        return;
    }

    // Verify actual sensor state. Use has_real_runout() (not has_any_runout())
    // so a runout sensor on an intentionally-empty / never-loaded AMS lane does
    // NOT raise the idle modal — e.g. a multi-color print using heads 0+2 with
    // head 1 left empty. A lane that was loaded and lost filament mid-use still
    // counts as a real runout. (Snapmaker U1 false-alarm fix.)
    if (!fsm.has_real_runout()) {
        spdlog::debug("[PrintStatusWidget] No real runout detected - skipping modal");
        return;
    }

    // Check suppression logic (AMS without bypass, wizard active, etc.)
    if (!get_runtime_config()->should_show_runout_modal()) {
        spdlog::debug("[PrintStatusWidget] Runout modal suppressed by runtime config");
        return;
    }

    // A manual load/unload deliberately drags filament past the runout sensor;
    // the resulting empty reading is not a real runout. Mirrors the toast
    // suppression in FilamentSensorManager (is_filament_operation_active()).
    // This is the idle case that fired the spurious modal on the U1 when a lane
    // was unloaded by hand while the printer sat idle.
    if (AmsState::instance().is_filament_operation_active()) {
        spdlog::debug(
            "[PrintStatusWidget] AMS filament operation in progress - skipping runout modal");
        return;
    }

    if (runout_modal_shown_) {
        spdlog::debug("[PrintStatusWidget] Runout modal already shown - skipping");
        return;
    }

    // Raised once per printer for these empty sensors: a switch away and back,
    // or a reconnect, rebuilds this widget but is no new information.
    if (fsm.idle_runout_acknowledged()) {
        spdlog::debug("[PrintStatusWidget] Idle runout already raised for this printer - "
                      "waiting for filament to return");
        return;
    }

    // Only show if the machine is genuinely between jobs: Idle, Complete and
    // Cancelled, plus Preparing, which the wire could not express. A "load
    // filament" dialog on top of a start the user just committed to is an
    // ambush, and the block below would burn the one-shot grace on the way past.
    const PrintState lifecycle = printer_state_.print_state().get_print_lifecycle();
    if (lifecycle != PrintState::Idle && lifecycle != PrintState::Complete &&
        lifecycle != PrintState::Cancelled) {
        spdlog::debug(
            "[PrintStatusWidget] Print active (lifecycle={}) - skipping idle runout modal",
            static_cast<int>(lifecycle));
        return;
    }

    // Some backends (Snapmaker U1) drive load/unload entirely on their own, so an
    // idle lane going empty — a hand-pull, or a lane simply left unloaded — needs
    // no operator action and the runout-guidance modal is just noise. Other
    // backends that require manual intervention keep the idle modal. Mid-print
    // runout is a separate path (FilamentRunoutHandler) and is unaffected.
    if (auto* backend = AmsState::instance().get_backend();
        backend && backend->should_suppress_idle_runout_modal()) {
        spdlog::debug("[PrintStatusWidget] AMS idle - suppressing runout modal");
        return;
    }

    // An unload the user just asked for ends by dragging filament off the
    // sensor. is_filament_operation_active() above only covers the window while
    // the action runs, and the removal edge can land seconds after it finishes.
    // Taken last, immediately before the modal: it is one-shot, so consuming it
    // above a gate that returns anyway burns it on a call that could never have
    // shown anything, and the deliberate unload it was armed for pops the modal
    // unsuppressed.
    // Spending it acknowledges the empty sensors, so every other Print Status
    // copy and a later return home see them as already handled.
    if (AmsState::instance().consume_post_unload_runout_grace()) {
        spdlog::info("[PrintStatusWidget] Skipping runout modal — filament left after an unload");
        fsm.acknowledge_idle_runout();
        return;
    }

    // A dialog already up stays as it was raised: the sensors that emptied
    // since have not been shown to anyone, so they stay unacknowledged.
    const bool already_open = runout_modal_.is_visible();
    spdlog::info("[PrintStatusWidget] Showing idle runout modal");
    show_idle_runout_modal();
    runout_modal_shown_ = true;
    if (!already_open) {
        fsm.acknowledge_idle_runout();
    }
}

void PrintStatusWidget::trigger_idle_runout_check() {
    spdlog::debug("[PrintStatusWidget] Triggering deferred runout check");
    runout_modal_shown_ = false;
    check_and_show_idle_runout_modal();
}

void PrintStatusWidget::show_idle_runout_modal() {
    if (runout_modal_.is_visible()) {
        return;
    }

    // A detected runout is a warning, not an advisory tap. State it here rather
    // than inheriting: the subject is shared with the home tile's tap modal,
    // which sets it the other way — see RunoutGuidanceModal::set_advisory().
    runout_modal_.set_advisory(false);

    // The widget is recycled by the panel manager (attach A -> detach A ->
    // attach B) and destroyed on dashboard rebuild, while RunoutGuidanceModal
    // retains this callback until it is overwritten. Guard with the same
    // AsyncLifetimeGuard token FilamentRunoutHandler uses; the press arrives on
    // the main thread, so a plain expired() check is correct here.
    auto token = lifetime_.token();
    runout_modal_.set_on_load_filament([this, token]() {
        if (token.expired())
            return;
        spdlog::info("[PrintStatusWidget] User chose to load filament (idle)");
        dispatch_load();
    });

    runout_modal_.set_on_resume([]() {
        // Resume not applicable when idle
    });

    runout_modal_.set_on_cancel_print([]() {
        // Cancel not applicable when idle
    });

    runout_modal_.show(parent_screen_);
}

void PrintStatusWidget::dispatch_load() {
    AmsBackend* backend = AmsState::instance().get_backend();
    // This dialog has no slot picker: an idle runout names its head, and with
    // no lane named the backend's active slot is the target.
    const int slot = helix::ui::runout_target_slot(
        backend, helix::FilamentSensorManager::instance().real_runout_lane(), /*load=*/true);
    helix::ui::execute_filament_load(backend, slot, "[PrintStatusWidget]");
}

namespace helix {

LastPrintText describe_last_print(const PrintHistoryJob& job, double now_s) {
    LastPrintText text;
    text.filename = helix::gcode::get_job_display_name(job.filename);

    const double when_s = job_timestamp(job);
    const long delta_s = static_cast<long>(now_s - when_s);
    if (job.status == PrintJobStatus::COMPLETED) {
        // Each branch is a whole sentence with the number as a placeholder. The
        // unit stays inside the key rather than being appended, because a locale
        // may put it before the number or attach a particle to it.
        if (when_s <= 0) {
            text.when = lv_tr("Completed");
        } else if (delta_s < 60) {
            text.when = lv_tr("Completed just now");
        } else if (delta_s < 3600) {
            text.when = fmt::format(lv_tr("Completed {}m ago"), delta_s / 60);
        } else if (delta_s < 86400) {
            text.when = fmt::format(lv_tr("Completed {}h ago"), delta_s / 3600);
        } else {
            text.when = fmt::format(lv_tr("Completed {}d ago"), delta_s / 86400);
        }
    } else {
        // The idle tile never shows the running print, so an in_progress row
        // here is one Moonraker has not finalised: it gets no status word.
        const bool ended =
            job.status == PrintJobStatus::CANCELLED || job.status == PrintJobStatus::ERROR;
        const char* status = ended ? lv_tr(status_to_label(job.status)) : "";
        const std::string age = when_s > 0
                                    ? helix::display_format::format_relative_time(
                                          static_cast<uint64_t>(std::max(0L, delta_s)) * 1000)
                                    : "";
        text.when = (*status && !age.empty()) ? fmt::format("{} • {}", status, age) : status + age;
    }

    // Durations format in whole seconds, so anything under one reads "0s": no
    // time recorded, which the card hides like a zero.
    const std::string duration =
        job.print_duration >= 1   ? helix::format::duration(static_cast<int>(job.print_duration))
        : job.total_duration >= 1 ? helix::format::duration(static_cast<int>(job.total_duration))
                                  : "";
    const bool has_filament = job.filament_used > 0 && !job.filament_str.empty();
    if (has_filament && !duration.empty()) {
        text.meta = fmt::format(lv_tr("{} filament • {}"), job.filament_str, duration);
    } else if (has_filament) {
        text.meta = fmt::format(lv_tr("{} filament"), job.filament_str);
    } else {
        text.meta = duration;
    }
    return text;
}

} // namespace helix

namespace {
void open_temp_graph_for(lv_event_t* e, TempGraphOverlay::Mode mode) {
    // Stop bubbling so the tap doesn't also reach print_card_clicked_cb on the
    // surrounding tile and navigate away.
    lv_event_stop_bubbling(e);
    auto* owner = panel_widget_from_event<PrintStatusWidget>(e);
    if (!owner)
        return;
    lv_obj_t* parent_screen = lv_screen_active();
    get_global_temp_graph_overlay().open(mode, parent_screen);
}
} // namespace
