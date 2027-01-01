// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_sound_preview_overlay.h"

#include "ui_button.h"
#include "ui_callback_helpers.h"
#include "ui_settings_sound.h"
#include "ui_utils.h"

#include "audio_settings_manager.h"
#include "device_display_name.h"
#include "sound_manager.h"
#include "theme_manager.h"
#include "translation_loader.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>

namespace helix::settings {

namespace {

enum Group { kPrinting, kAlerts, kTouch, kOther, kGroupCount };

struct KnownSound {
    const char* name;
    Group group;
    const char* label; ///< translation key
    const char* icon;
};

// Table order is tile order within a group.
constexpr KnownSound kKnownSounds[] = {
    {"startup", kPrinting, TR_NOOP("Startup"), "power"},
    {"print_start", kPrinting, TR_NOOP("Starting"), "printer_3d"},
    {"print_complete", kPrinting, TR_NOOP("Complete"), "check_circle"},
    {"print_cancelled", kPrinting, TR_NOOP("Canceled"), "close_circle"},
    {"error_tone", kAlerts, TR_NOOP("Error"), "alert_circle"},
    {"error_alert", kAlerts, TR_NOOP("Error Alert"), "alert"},
    {"alarm_urgent", kAlerts, TR_NOOP("Alarm"), "bell"},
    {"button_tap", kTouch, TR_NOOP("Tap"), "play_circle"},
    {"nav_forward", kTouch, TR_NOOP("Forward"), "arrow_right"},
    {"nav_back", kTouch, TR_NOOP("Back"), "arrow_left"},
    {"dropdown_open", kTouch, TR_NOOP("Menu"), "chevron_down"},
    {"toggle_on", kTouch, TR_NOOP("Switch On"), "check_box"},
    {"toggle_off", kTouch, TR_NOOP("Switch Off"), "check_box_outline_blank"},
    {"test_beep", kTouch, TR_NOOP("Test Beep"), "volume_high"},
};

/// Descriptions of the shipped themes (assets/config/sounds), as translation keys.
/// A theme saying anything else shows its own text.
constexpr const char* kShippedDescriptions[] = {
    TR_NOOP("Sonar pings, bubbles and whale calls"),
    TR_NOOP("Balanced, tasteful sound theme"),
    TR_NOOP("Soft struck-glass bells that ring and fade"),
    TR_NOOP("Dark synthwave in C minor: hollow muted lead, saw chords and filter sweeps"),
    TR_NOOP("Completion and error sounds only, no UI interaction sounds"),
    TR_NOOP("Camera shutters, latches and fine gears"),
    TR_NOOP("8-bit chiptune: square waves, fast arpeggios and game-style chirps"),
};

constexpr const char* kTileContainers[kGroupCount] = {"sound_tiles_printing", "sound_tiles_alerts",
                                                      "sound_tiles_touch", "sound_tiles_other"};

void add_tile(lv_obj_t* parent, int index, const char* label, const char* tag, const char* icon) {
    const std::string value = std::to_string(index);
    // The label is set on the built tile: as an attribute, a name starting with
    // '#', '$' or '@' reads as a reference.
    const char* attrs[] = {"value",    value.c_str(), "user_data", value.c_str(), "text", " ",
                           "text_tag", tag,           "icon",      icon,          nullptr};
    auto* tile = static_cast<lv_obj_t*>(lv_xml_create(parent, "sound_preview_tile", attrs));
    if (!tile) {
        spdlog::warn("[SoundPreview] Failed to create a tile for '{}'", label);
        return;
    }
    ui_button_set_text(lv_obj_find_by_name(tile, "sound_tile_button"), label);
}

} // namespace

SoundPreviewOverlay::~SoundPreviewOverlay() {
    deinit_subjects_base(subjects_);
}

void SoundPreviewOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(theme_subject_, 0, "sound_preview_theme", subjects_);
    UI_MANAGED_SUBJECT_INT(lit_subject_, -1, "sound_preview_playing", subjects_);
    UI_MANAGED_SUBJECT_INT(playing_all_subject_, 0, "sound_preview_playing_all", subjects_);
    UI_MANAGED_SUBJECT_INT(printing_count_subject_, 0, "sound_preview_count_printing", subjects_);
    UI_MANAGED_SUBJECT_INT(alerts_count_subject_, 0, "sound_preview_count_alerts", subjects_);
    UI_MANAGED_SUBJECT_INT(touch_count_subject_, 0, "sound_preview_count_touch", subjects_);
    UI_MANAGED_SUBJECT_INT(other_count_subject_, 0, "sound_preview_count_other", subjects_);
    UI_MANAGED_SUBJECT_STRING(description_subject_, description_buf_, "",
                              "sound_preview_description", subjects_);
}

void SoundPreviewOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_sound_preview_theme",
         [](lv_event_t* e) {
             if (auto index = helix::ui::event_user_int(e)) {
                 get_sound_preview_overlay().pick_theme(*index);
             }
         }},
        {"on_sound_preview_tile",
         [](lv_event_t* e) {
             if (auto index = helix::ui::event_user_int(e)) {
                 get_sound_preview_overlay().pick_tile(*index);
             }
         }},
        {"on_sound_preview_play_all", [](lv_event_t*) { get_sound_preview_overlay().play_all(); }},
        {"on_sound_preview_stop", [](lv_event_t*) { get_sound_preview_overlay().stop_preview(); }},
    });
}

void SoundPreviewOverlay::on_activate() {
    OverlayBase::on_activate();
    if (!overlay_root_) {
        return;
    }
    helix::SoundManager::instance().ensure_theme_loaded();
    populate_themes();
    populate_sounds();
}

void SoundPreviewOverlay::on_deactivating(DeactivateReason) {
    stop_preview();
}

void SoundPreviewOverlay::populate_themes() {
    // The layout declares one of the two containers: rows beside the sounds,
    // or chips above them.
    lv_obj_t* rows = lv_obj_find_by_name(overlay_root_, "sound_theme_rows");
    lv_obj_t* list = rows ? rows : lv_obj_find_by_name(overlay_root_, "sound_theme_chips");
    if (!list) {
        return;
    }
    helix::ui::safe_clean_children(list);

    themes_ = helix::SoundManager::instance().get_available_themes();
    const std::string current = AudioSettingsManager::instance().get_sound_theme();
    const auto found = std::find(themes_.begin(), themes_.end(), current);
    lv_subject_set_int(&theme_subject_,
                       found == themes_.end() ? -1 : static_cast<int>(found - themes_.begin()));

    // A '#' const in an attribute passed from C++ is not resolved, so the row
    // height goes in as pixels.
    const std::string row_height = std::to_string(theme_manager_get_spacing("touch_target_min"));

    for (size_t i = 0; i < themes_.size(); ++i) {
        const std::string index = std::to_string(i);
        const char* attrs[] = {"selected_subject",
                               "sound_preview_theme",
                               "selected_value",
                               index.c_str(),
                               "callback",
                               "on_sound_preview_theme",
                               "index",
                               index.c_str(),
                               rows ? "height" : nullptr,
                               row_height.c_str(),
                               nullptr};
        auto* item = static_cast<lv_obj_t*>(
            lv_xml_create(list, rows ? "picker_option_row" : "choice_chip", attrs));
        if (!item) {
            continue;
        }
        if (lv_obj_t* label = lv_obj_find_by_name(item, rows ? "option_label" : "chip_label")) {
            lv_label_set_text(label,
                              helix::AudioSettingsManager::sound_theme_label(themes_[i]).c_str());
        }
        if (static_cast<int>(i) == lv_subject_get_int(&theme_subject_)) {
            lv_obj_update_layout(list);
            lv_obj_scroll_to_view(item, LV_ANIM_OFF);
        }
    }
}

void SoundPreviewOverlay::populate_sounds() {
    auto& sound = helix::SoundManager::instance();
    std::vector<std::string> unknown = sound.get_sound_names();
    const std::string description = sound.current_theme_description();
    const bool shipped =
        std::any_of(std::begin(kShippedDescriptions), std::end(kShippedDescriptions),
                    [&](const char* text) { return description == text; });
    lv_subject_set_string(&description_subject_,
                          shipped ? lv_tr(description.c_str()) : description.c_str());

    lv_obj_t* containers[kGroupCount] = {};
    for (int g = 0; g < kGroupCount; ++g) {
        containers[g] = helix::ui::find_required(overlay_root_, kTileContainers[g], get_name());
        if (!containers[g]) {
            return;
        }
        helix::ui::safe_clean_children(containers[g]);
    }

    tiles_.clear();
    int counts[kGroupCount] = {};
    for (const auto& known : kKnownSounds) {
        const auto it = std::find(unknown.begin(), unknown.end(), known.name);
        if (it == unknown.end()) {
            continue;
        }
        unknown.erase(it);
        add_tile(containers[known.group], static_cast<int>(tiles_.size()), lv_tr(known.label),
                 known.label, known.icon);
        tiles_.emplace_back(known.name);
        ++counts[known.group];
    }
    for (const auto& name : unknown) {
        add_tile(containers[kOther], static_cast<int>(tiles_.size()),
                 helix::prettify_name(name).c_str(), "", "play");
        tiles_.push_back(name);
        ++counts[kOther];
    }

    lv_subject_set_int(&printing_count_subject_, counts[kPrinting]);
    lv_subject_set_int(&alerts_count_subject_, counts[kAlerts]);
    lv_subject_set_int(&touch_count_subject_, counts[kTouch]);
    lv_subject_set_int(&other_count_subject_, counts[kOther]);
}

void SoundPreviewOverlay::pick_theme(int index) {
    if (index < 0 || index >= static_cast<int>(themes_.size())) {
        return;
    }
    stop_preview();
    if (!apply_sound_theme(themes_[static_cast<size_t>(index)], nullptr)) {
        populate_themes();
        return;
    }
    lv_subject_set_int(&theme_subject_, index);
    populate_sounds();

    for (const char* greeting : {"startup", "print_complete"}) {
        const auto it = std::find(tiles_.begin(), tiles_.end(), greeting);
        if (it != tiles_.end()) {
            play_tile(static_cast<int>(it - tiles_.begin()));
            return;
        }
    }
}

void SoundPreviewOverlay::pick_tile(int index) {
    set_playing_all(false);
    play_tile(index);
}

void SoundPreviewOverlay::play_all() {
    if (tiles_.empty()) {
        return;
    }
    set_playing_all(true);
    next_ = 1;
    play_tile(0);
}

void SoundPreviewOverlay::stop_preview() {
    helix::SoundManager::instance().stop_playback(ticket_);
    set_playing_all(false);
    set_lit(-1);
    timer_.reset();
}

void SoundPreviewOverlay::play_tile(int index) {
    if (index < 0 || index >= static_cast<int>(tiles_.size())) {
        return;
    }
    ticket_ = helix::SoundManager::instance().audition(tiles_[static_cast<size_t>(index)]);
    set_lit(index);
    since_ = lv_tick_get();
    if (!timer_) {
        timer_.reset(lv_timer_create(
            [](lv_timer_t* t) {
                static_cast<SoundPreviewOverlay*>(lv_timer_get_user_data(t))->tick();
            },
            kPollMs, this));
    }
}

void SoundPreviewOverlay::tick() {
    if (lv_subject_get_int(&lit_subject_) >= 0) {
        if (lv_tick_elaps(since_) < kMinLitMs ||
            helix::SoundManager::instance().is_sounding(ticket_)) {
            return;
        }
        set_lit(-1);
        since_ = lv_tick_get();
        if (!lv_subject_get_int(&playing_all_subject_)) {
            timer_.reset();
        }
        return;
    }
    if (lv_tick_elaps(since_) < kGapMs) {
        return;
    }
    if (next_ < static_cast<int>(tiles_.size())) {
        play_tile(next_++);
    } else {
        set_playing_all(false);
        timer_.reset();
    }
}

void SoundPreviewOverlay::set_lit(int index) {
    // A tap toggles nothing: the checked state follows this subject, so a
    // repeat of the same value is pushed through to it.
    lv_subject_set_int(&lit_subject_, index);
    lv_subject_notify(&lit_subject_);
}

void SoundPreviewOverlay::set_playing_all(bool playing) {
    lv_subject_set_int(&playing_all_subject_, playing ? 1 : 0);
}

} // namespace helix::settings
