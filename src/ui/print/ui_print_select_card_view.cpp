// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_card_view.h"

#include "ui_gradient_canvas.h"
#include "ui_panel_print_select.h" // For PrintFileData, CardDimensions
#include "ui_utils.h"

#include "core/gcode_filename.h"
#include "core/subject.h"
#include "helix_fs.h"
#include "lv_draw_buf_guard.h"
#include "sound_manager.h"
#include "system/subject_registry.h"
#include "theme_manager.h"
#include "thumbnail_processor.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

using helix::gcode::strip_gcode_extension;

namespace helix::ui {

// Static Methods

std::string PrintSelectCardView::get_default_thumbnail() {
    // Empty sentinel — views key the cube_outline icon on empty path.
    return {};
}

bool PrintSelectCardView::is_placeholder_thumbnail(const std::string& path) {
    return path.empty();
}

bool PrintSelectCardView::has_real_thumbnail(const std::string& path) {
    if (path.empty() || is_placeholder_thumbnail(path))
        return false;
    // Strip LVGL "A:" drive prefix for OS filesystem check
    std::string_view fs_path = path;
    if (fs_path.substr(0, 2) == "A:")
        fs_path.remove_prefix(2);
    return helix::fs::exists(std::string(fs_path));
}

// Construction / Destruction

PrintSelectCardView::PrintSelectCardView() {
    spdlog::trace("[PrintSelectCardView] Constructed");
}

PrintSelectCardView::~PrintSelectCardView() {
    cleanup();
    spdlog::trace("[PrintSelectCardView] Destroyed");
}

// Setup / Cleanup

bool PrintSelectCardView::setup(lv_obj_t* container, FileClickCallback on_file_click,
                                MetadataFetchCallback on_metadata_fetch) {
    VirtualRowList::Rows rows;
    rows.build = [this](lv_obj_t* parent) { return build_card(parent); };
    rows.window_changed = std::move(on_metadata_fetch);
    rows.dropped = [this] { drop_card_data(); };
#if defined(HELIX_PLATFORM_ESP32)
    rows.parked = [this](size_t slot) {
        release_esp_thumbnail(list_.row(slot), *card_data_[slot]);
    };
#endif
    if (!list_.setup(container, nullptr, std::move(rows))) {
        return false;
    }
    on_file_click_ = std::move(on_file_click);
    return true;
}

void PrintSelectCardView::drop_card_data() {
    stop_prebuild();

    // Reset subjects - this properly removes all attached observers.
    // We reset each subject instead of calling lv_observer_delete() because
    // widget-bound observers (from lv_label_bind_text, lv_obj_bind_flag_if_*)
    // can be auto-removed by LVGL when widgets are deleted, leaving dangling
    // pointers. Working from the subject side is always safe since we own them.
    if (lv_is_initialized()) {
        for (auto& data : card_data_) {
            if (data) {
                data->filename_subject.reset();
                data->time_subject.reset();
                data->filament_subject.reset();
                data->folder_type_subject.reset();
                data->thumbnail_state_subject.reset();
            }
        }
    }

    // Release theme observer before freeing gradient buffer
    theme_observer_.reset();

    // Free cached gradient buffer. Cards were still compositing it in the
    // last refresh, so the drain must precede the free.
    helix::safe_draw_buf_destroy(cached_gradient_, "ps_grad");
    cached_gradient_w_ = 0;
    cached_gradient_h_ = 0;

    card_data_.clear();
    pool_initialized_ = false;
}

void PrintSelectCardView::cleanup() {
    list_.cleanup();
}

// Gradient Cache

// The color the cards sit on, when it is one solid color: the nearest ancestor
// that paints an opaque, ungraded, image-free background.
static bool solid_color_behind(lv_obj_t* obj, lv_color_t* out) {
    for (lv_obj_t* o = obj; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_get_style_bg_image_src(o, LV_PART_MAIN) != nullptr)
            return false;
        const lv_opa_t opa = lv_obj_get_style_bg_opa(o, LV_PART_MAIN);
        if (opa == LV_OPA_TRANSP)
            continue;
        if (opa < LV_OPA_COVER ||
            lv_obj_get_style_bg_grad_dir(o, LV_PART_MAIN) != LV_GRAD_DIR_NONE ||
            lv_obj_get_style_bg_grad(o, LV_PART_MAIN) != nullptr)
            return false;
        *out = lv_obj_get_style_bg_color(o, LV_PART_MAIN);
        return true;
    }
    return false;
}

void PrintSelectCardView::ensure_gradient_cache(int32_t card_width, int32_t card_height) {
    bool dark = theme_manager_is_dark_mode();
    lv_color_t behind = lv_color_black();
    const bool solid = solid_color_behind(list_.container(), &behind);
    const uint32_t behind_key = solid ? lv_color_to_u32(behind) : 0;

    if (cached_gradient_ && cached_gradient_w_ == card_width && cached_gradient_h_ == card_height &&
        cached_gradient_dark_ == dark && cached_gradient_behind_ == behind_key) {
        return;
    }

    // Create new buffer BEFORE destroying old — lv_image_set_src triggers
    // lv_obj_update_layout which walks sibling cards. If the old buffer were
    // freed first, siblings still referencing it would hit use-after-free
    // during the layout walk (#788, #790).
    int32_t radius = theme_manager_get_spacing("border_radius");
    lv_draw_buf_t* old_gradient = cached_gradient_;
    // On a solid background the corners are flattened onto it, so every card
    // draws a plain copy instead of blending a full-card alpha image.
    cached_gradient_ = solid ? helix::ui::gradient_canvas_create_opaque_buf(
                                   card_width, card_height, dark, radius, behind,
                                   theme_manager_get_color("card_bg"))
                             : ui_gradient_canvas_create_buf(card_width, card_height, dark, radius);
    cached_gradient_behind_ = behind_key;
    cached_gradient_w_ = card_width;
    cached_gradient_h_ = card_height;
    cached_gradient_dark_ = dark;

    // Update ALL pool cards to reference the new buffer immediately
    for (size_t slot = 0; slot < list_.slot_count(); slot++) {
        apply_gradient_to_card(list_.row(slot));
    }

    // Now safe to destroy old buffer — no card references it, but a blend of
    // it may still be in flight on the render thread.
    helix::safe_draw_buf_destroy(old_gradient, "ps_grad");
}

void PrintSelectCardView::release_gradient() {
    if (!cached_gradient_)
        return;
    // Every card lets go of the buffer before it is freed.
    for (size_t slot = 0; slot < list_.slot_count(); slot++) {
        if (lv_obj_t* gradient_bg = lv_obj_find_by_name(list_.row(slot), "gradient_bg"))
            lv_image_set_src(gradient_bg, nullptr);
    }
    helix::safe_draw_buf_destroy(cached_gradient_, "ps_grad");
}

void PrintSelectCardView::restore_gradient() {
    if (!cached_gradient_ && cached_gradient_w_ > 0 && cached_gradient_h_ > 0)
        ensure_gradient_cache(cached_gradient_w_, cached_gradient_h_);
}

void PrintSelectCardView::apply_gradient_to_card(lv_obj_t* card) {
    if (!cached_gradient_ || !card)
        return;

    lv_obj_t* gradient_bg = lv_obj_find_by_name(card, "gradient_bg");
    if (gradient_bg) {
        lv_image_set_src(gradient_bg, cached_gradient_);
    }
}

// Pool Initialization

void PrintSelectCardView::use_dimensions(const CardDimensions& dims) {
    list_.set_grid(dims.num_columns, dims.card_height);
    if (!list_.container() || pool_initialized_) {
        return;
    }
    pool_initialized_ = true;

    lv_obj_update_layout(list_.container());

    ensure_gradient_cache(dims.card_width, dims.card_height);

    // Observe theme changes to re-render gradient for dark/light switch
    lv_subject_t* theme_subject = theme_manager_get_changed_subject();
    if (theme_subject) {
        theme_observer_ = ObserverGuard(
            theme_subject,
            [](lv_observer_t* observer, lv_subject_t*) {
                auto* self = static_cast<PrintSelectCardView*>(lv_observer_get_user_data(observer));
                if (self && self->cached_gradient_) {
                    // Force cache invalidation by resetting dark mode flag
                    self->cached_gradient_dark_ = !theme_manager_is_dark_mode();
                    self->ensure_gradient_cache(self->cached_gradient_w_, self->cached_gradient_h_);
                }
            },
            this);
    }
}

lv_obj_t* PrintSelectCardView::build_card(lv_obj_t* container) {
    const std::string placeholder_thumb = get_default_thumbnail();
    const char* attrs[] = {"thumbnail_src",
                           placeholder_thumb.c_str(),
                           "filename",
                           "",
                           "print_time",
                           "",
                           "filament_weight",
                           "",
                           NULL};

    lv_obj_t* card = static_cast<lv_obj_t*>(lv_xml_create(container, kComponentName, attrs));

    if (!card) {
        return nullptr;
    }
    lv_obj_set_style_flex_grow(card, 0, LV_PART_MAIN);

    // Tap and hold handlers attached ONCE at pool creation.
    lv_obj_add_event_cb(card, on_card_clicked, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(card, on_card_long_pressed, LV_EVENT_LONG_PRESSED, this);

    auto data = std::make_unique<CardWidgetData>();

    data->filename_subject.init_string(data->filename_buf, nullptr, sizeof(data->filename_buf), "");
    data->time_subject.init_string(data->time_buf, nullptr, sizeof(data->time_buf), "--");
    data->filament_subject.init_string(data->filament_buf, nullptr, sizeof(data->filament_buf),
                                       "--");
    // folder_type: 0=file, 1=directory, 2=parent directory (..)
    data->folder_type_subject.init_int(0);
    // thumbnail_state: 0=real thumbnail, 1=placeholder (show icon), 2=directory
    data->thumbnail_state_subject.init_int(1);

    lv_obj_t* filename_label = lv_obj_find_by_name(card, "filename_label");
    if (filename_label) {
        data->filename_observer = lv_label_bind_text(filename_label, &data->filename_subject, "%s");
    }

    lv_obj_t* time_label = lv_obj_find_by_name(card, "time_label");
    if (time_label) {
        data->time_observer = lv_label_bind_text(time_label, &data->time_subject, "%s");
    }

    lv_obj_t* filament_label = lv_obj_find_by_name(card, "filament_label");
    if (filament_label) {
        data->filament_observer = lv_label_bind_text(filament_label, &data->filament_subject, "%s");
    }

    // Bind directory-related visibility (declarative UI pattern)
    // folder_type: 0=file, 1=directory, 2=parent directory
    lv_obj_t* metadata_row = lv_obj_find_by_name(card, "metadata_row");
    if (metadata_row) {
        // Hide metadata row for any directory (folder_type != 0)
        data->metadata_row_observer = lv_obj_bind_flag_if_not_eq(
            metadata_row, &data->folder_type_subject, LV_OBJ_FLAG_HIDDEN, 0);
    }

    lv_obj_t* folder_icon = lv_obj_find_by_name(card, "folder_icon");
    if (folder_icon) {
        // Show folder icon only for regular directories (folder_type == 1)
        data->folder_icon_observer = lv_obj_bind_flag_if_not_eq(
            folder_icon, &data->folder_type_subject, LV_OBJ_FLAG_HIDDEN, 1);
    }

    lv_obj_t* parent_dir_icon = lv_obj_find_by_name(card, "parent_dir_icon");
    if (parent_dir_icon) {
        // Show parent dir icon only for ".." entries (folder_type == 2)
        data->parent_dir_icon_observer = lv_obj_bind_flag_if_not_eq(
            parent_dir_icon, &data->folder_type_subject, LV_OBJ_FLAG_HIDDEN, 2);
    }

    // Bind thumbnail/placeholder icon visibility to thumbnail_state
    // 0=real thumbnail, 1=placeholder (show cube icon), 2=directory (hide both)
    lv_obj_t* thumbnail = lv_obj_find_by_name(card, "thumbnail");
    if (thumbnail) {
        data->thumbnail_observer = lv_obj_bind_flag_if_not_eq(
            thumbnail, &data->thumbnail_state_subject, LV_OBJ_FLAG_HIDDEN, 0);
    }

    lv_obj_t* no_thumb_icon = lv_obj_find_by_name(card, "no_thumbnail_icon");
    if (no_thumb_icon) {
        data->no_thumb_icon_observer = lv_obj_bind_flag_if_not_eq(
            no_thumb_icon, &data->thumbnail_state_subject, LV_OBJ_FLAG_HIDDEN, 1);
    }

    apply_gradient_to_card(card);
    card_data_.push_back(std::move(data));
    return card;
}

void PrintSelectCardView::prebuild(const CardDimensions& dims, size_t expected_files) {
    stop_prebuild();
    if (!list_.container() || dims.num_columns <= 0) {
        return;
    }
    use_dimensions(dims);

    // An unknown count is bounded by the rows one screen can show.
    prebuild_target_ = list_.shown_at_top(std::min<size_t>(expected_files, 1U << 16));
    if (list_.slot_count() >= prebuild_target_) {
        return;
    }

    // One card per tick. LVGL measures the period from the start of a tick and
    // a card takes tens of ms to build, so the period has to be well past that
    // for the display refresh and input to run between cards. The tick ends the
    // timer itself; it never runs out on its own.
    constexpr uint32_t kPrebuildTickMs = 100;
    prebuild_timer_.reset(lv_timer_create(on_prebuild_tick, kPrebuildTickMs, this));
    spdlog::debug("[PrintSelectCardView] Prebuilding pool {} -> {}", list_.slot_count(),
                  prebuild_target_);
}

void PrintSelectCardView::stop_prebuild() {
    prebuild_timer_.reset();
}

void PrintSelectCardView::on_prebuild_tick(lv_timer_t* timer) {
    auto* self = static_cast<PrintSelectCardView*>(lv_timer_get_user_data(timer));
    const size_t before = self->list_.slot_count();
    if (before < self->prebuild_target_) {
        self->list_.ensure_slots(before + 1);
    }
    const size_t built = self->list_.slot_count();
    if (built >= self->prebuild_target_ || built == before) {
        self->stop_prebuild();
    }
}

// Card Configuration

#if defined(HELIX_PLATFORM_ESP32)
void PrintSelectCardView::release_esp_thumbnails() {
    for (size_t slot = 0; slot < card_data_.size(); ++slot) {
        release_esp_thumbnail(list_.row(slot), *card_data_[slot]);
        lv_subject_set_int(&card_data_[slot]->thumbnail_state_subject, 1);
    }
    // The next pass rebinds every card and reports the window again, which is
    // what fetches the thumbnails back.
    list_.forget_shown();
}

void PrintSelectCardView::release_esp_thumbnail(lv_obj_t* card, CardWidgetData& data) {
    if (!data.esp_thumbnail) {
        return;
    }
    // The image must stop pointing at the buffer before the buffer can go.
    if (lv_obj_t* thumb_img = lv_obj_find_by_name(card, "thumbnail")) {
        lv_image_set_src(thumb_img, nullptr);
    }
    data.esp_thumbnail.reset();
}
#endif

namespace {

/// Points `img` at `src` unless it already shows it. lv_image_set_src redraws the
/// image even for the source it has, and a metadata refresh re-applies every
/// card's thumbnail, so an unchanged card would otherwise repaint.
void set_thumbnail_src(lv_obj_t* img, const void* src) {
    const void* current = lv_image_get_src(img);
    if (current == src) {
        return;
    }
    if (current && src && lv_image_src_get_type(current) == LV_IMAGE_SRC_FILE &&
        lv_image_src_get_type(src) == LV_IMAGE_SRC_FILE &&
        std::strcmp(static_cast<const char*>(current), static_cast<const char*>(src)) == 0) {
        return;
    }
    lv_image_set_src(img, src);
}

} // namespace

void PrintSelectCardView::apply_thumbnail(lv_obj_t* card, CardWidgetData& data,
                                          const PrintFileData& file) {
    // Update thumbnail state (observers handle visibility declaratively)
    // 0=real thumbnail, 1=placeholder (show cube icon), 2=directory (hide both)
#if defined(HELIX_PLATFORM_ESP32)
    if (file.is_dir || !file.esp_thumbnail) {
        release_esp_thumbnail(card, data);
    }
#endif
    if (file.is_dir) {
        lv_subject_set_int(&data.thumbnail_state_subject, 2);
    } else {
        bool has_real_thumb = has_real_thumbnail(file.thumbnail_path);
#if defined(HELIX_PLATFORM_ESP32)
        // No disk thumbnail cache on this platform: a fetched
        // thumbnail lives in file.esp_thumbnail (PSRAM) instead of a file at
        // file.thumbnail_path, so has_real_thumbnail()'s on-disk exists
        // check alone would always report false here.
        bool has_psram_thumb = static_cast<bool>(file.esp_thumbnail);
        has_real_thumb = has_real_thumb || has_psram_thumb;
#endif
        if (has_real_thumb) {
            lv_obj_t* thumb_img = lv_obj_find_by_name(card, "thumbnail");
            if (thumb_img) {
#if defined(HELIX_PLATFORM_ESP32)
                if (has_psram_thumb) {
                    // Keep the buffer alive in this pool slot for as long as
                    // the widget's `src` references it (see CardWidgetData
                    // comment). The previous thumbnail outlives the switch,
                    // since set_thumbnail_src reads the source it replaces.
                    auto previous = std::move(data.esp_thumbnail);
                    data.esp_thumbnail = file.esp_thumbnail;
                    set_thumbnail_src(thumb_img, data.esp_thumbnail->dsc());
                } else
#endif
                {
                    set_thumbnail_src(thumb_img, file.thumbnail_path.c_str());
                }
                // Size widget to match pre-scaled .bin target so LVGL uses 1:1 blit
                // instead of the scaled transform path (avoids per-frame bilinear scaling).
                // Re-read per update rather than caching in a function-local static: the
                // target tracks the measured card size, which changes on resize.
                auto target = helix::ThumbnailProcessor::get_target_for_display();
                lv_obj_set_size(thumb_img, target.width, target.height);
            }
            lv_subject_set_int(&data.thumbnail_state_subject, 0);
        } else {
            // A re-sliced file can come back at the same cache path with new
            // dimensions, so the next real thumbnail must load afresh.
            lv_obj_t* thumb_img = lv_obj_find_by_name(card, "thumbnail");
            if (thumb_img && lv_image_get_src(thumb_img)) {
                lv_image_set_src(thumb_img, nullptr);
            }
            lv_subject_set_int(&data.thumbnail_state_subject, 1);
        }
    }
}

bool PrintSelectCardView::update_thumbnail(size_t file_index, const PrintFileData& file) {
    for (size_t slot = 0; slot < card_data_.size(); ++slot) {
        if (list_.index_in(slot) == static_cast<ssize_t>(file_index)) {
            apply_thumbnail(list_.row(slot), *card_data_[slot], file);
            return true;
        }
    }
    return false;
}

void PrintSelectCardView::configure_card(size_t slot, size_t file_index, const PrintFileData& file,
                                         const CardDimensions& dims) {
    lv_obj_t* card = list_.row(slot);
    CardWidgetData* data = card_data_[slot].get();

    // Determine folder type: 0=file, 1=directory, 2=parent directory (..)
    int folder_type = 0;
    if (file.is_dir) {
        folder_type = (file.filename == "..") ? 2 : 1;
    }

    // Update display name (parent dir shows as "..", others append "/" for dirs)
    std::string display_name;
    if (file.filename == "..") {
        display_name = "..";
    } else if (file.is_dir) {
        helix::gcode::note_displayed_filename(file.filename);
        display_name = helix::gcode::compose_hangul(file.filename) + "/";
    } else {
        display_name = strip_gcode_extension(file.filename);
    }

    // Update subjects (declarative pattern - bindings react automatically)
    // A metadata refresh re-applies every card; unchanged text must not redraw.
    copy_string_if_changed(&data->filename_subject, display_name.c_str());
    copy_string_if_changed(&data->time_subject, file.print_time_str.c_str());
    copy_string_if_changed(&data->filament_subject, file.filament_str.c_str());
    lv_subject_set_int(&data->folder_type_subject, folder_type);

    apply_thumbnail(card, *data, file);

    // Note: metadata_row visibility, folder_icon, and thumbnail visibility
    // are handled declaratively via folder_type_subject bindings.
    // Overlay is content-sized so it adapts automatically.

    // Update card sizing (ensure_gradient_cache updates all cards if dims changed)
    lv_obj_set_width(card, dims.card_width);
    lv_obj_set_height(card, dims.card_height);

    ensure_gradient_cache(dims.card_width, dims.card_height);

    // Store file index for click handler
    lv_obj_set_user_data(card, reinterpret_cast<void*>(file_index));
}

// Population / Visibility

void PrintSelectCardView::populate(const std::vector<PrintFileData>& file_list,
                                   const CardDimensions& dims, bool preserve_scroll) {
    use_dimensions(dims);
    list_.populate(file_list.size(), preserve_scroll, [&](size_t slot, size_t index) {
        configure_card(slot, index, file_list[index], dims);
    });
}

void PrintSelectCardView::update_visible(const std::vector<PrintFileData>& file_list,
                                         const CardDimensions& dims) {
    list_.set_grid(dims.num_columns, dims.card_height);
    list_.update_visible(file_list.size(), [&](size_t slot, size_t index) {
        configure_card(slot, index, file_list[index], dims);
    });
}

void PrintSelectCardView::refresh_content(const std::vector<PrintFileData>& file_list,
                                          const CardDimensions& dims) {
    list_.refresh(file_list.size(), [&](size_t slot, size_t index) {
        configure_card(slot, index, file_list[index], dims);
    });
}

// Static Callbacks

void PrintSelectCardView::on_card_clicked(lv_event_t* e) {
    auto* self = static_cast<PrintSelectCardView*>(lv_event_get_user_data(e));
    auto* card = static_cast<lv_obj_t*>(lv_event_get_current_target(e));

    if (self && self->on_file_click_ && card) {
        auto file_index = reinterpret_cast<size_t>(lv_obj_get_user_data(card));
        self->on_file_click_(file_index);
    }
}

void PrintSelectCardView::on_card_long_pressed(lv_event_t* e) {
    auto* self = static_cast<PrintSelectCardView*>(lv_event_get_user_data(e));
    auto* card = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (!self || !card) {
        return;
    }

    // Resolve pool slot so we can check folder_type_subject for this card.
    // Only files (folder_type == 0) trigger long-press delete; directories and ".." are skipped.
    const ssize_t slot = self->list_.slot_of(card);
    if (slot < 0) {
        spdlog::warn("[PrintSelectCardView] long-press on card not in pool");
        return;
    }

    auto& data = self->card_data_[static_cast<size_t>(slot)];
    int32_t folder_type = lv_subject_get_int(&data->folder_type_subject);
    if (folder_type != 0) {
        spdlog::trace("[PrintSelectCardView] long-press ignored for non-file card (folder_type={})",
                      folder_type);
        return;
    }

    // The hold acts, so its release is not also a tap that opens the file.
    end_press(e);

    // Audible feedback. SoundManager::play() internally gates on the sound-enabled
    // and UI-sounds-enabled settings, so no guard needed here.
    SoundManager::instance().play("button_tap");

    if (self->on_file_long_press_) {
        auto file_index = reinterpret_cast<size_t>(lv_obj_get_user_data(card));
        spdlog::debug("[PrintSelectCardView] long-press fired for file_index={}", file_index);
        self->on_file_long_press_(file_index);
    }
}

} // namespace helix::ui
