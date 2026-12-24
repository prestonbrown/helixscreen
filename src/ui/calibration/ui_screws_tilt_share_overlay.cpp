// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_screws_tilt_share_overlay.h"

#include "ui_qr_code.h"

#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "screws_tilt_share_text.h"
#include "subject_managed_panel.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <lvgl.h>

namespace helix::ui {

namespace {

constexpr size_t kNameBufSize = 40;
constexpr size_t kZBufSize = 24;
constexpr size_t kAdjBufSize = 24;

/**
 * @brief Row subjects backing the panel's <repeat> expansion
 *
 * Deliberately process-wide rather than per-instance: the tree outlives the panel's
 * exit animation, so instance-owned subjects would be deinit'd while bound labels still
 * exist. Registering once and tearing down via StaticSubjectRegistry (which runs
 * before lv_deinit()) removes that ordering hazard entirely.
 */
struct ShareSubjects {
    helix::Subject count{};
    std::array<helix::Subject, ScrewsTiltShareOverlay::kMaxRows> name{};
    std::array<helix::Subject, ScrewsTiltShareOverlay::kMaxRows> z{};
    std::array<helix::Subject, ScrewsTiltShareOverlay::kMaxRows> adj{};

    char name_bufs[ScrewsTiltShareOverlay::kMaxRows][kNameBufSize] = {};
    char z_bufs[ScrewsTiltShareOverlay::kMaxRows][kZBufSize] = {};
    char adj_bufs[ScrewsTiltShareOverlay::kMaxRows][kAdjBufSize] = {};

    SubjectManager manager;
    bool initialized = false;
};

ShareSubjects& share_subjects() {
    static ShareSubjects s;
    return s;
}

void deinit_share_subjects() {
    auto& s = share_subjects();
    if (!s.initialized) {
        return;
    }
    s.manager.deinit_all();
    s.initialized = false;
    spdlog::debug("[ScrewsTiltShare] Subjects deinitialized");
}

void init_share_subjects() {
    auto& s = share_subjects();
    if (s.initialized) {
        return;
    }

    UI_MANAGED_SUBJECT_INT(s.count, 0, "screws_share_count", s.manager);

    for (size_t i = 0; i < ScrewsTiltShareOverlay::kMaxRows; i++) {
        char name_key[40];
        char z_key[40];
        char adj_key[40];
        std::snprintf(name_key, sizeof(name_key), "screws_share_%zu_name", i);
        std::snprintf(z_key, sizeof(z_key), "screws_share_%zu_z", i);
        std::snprintf(adj_key, sizeof(adj_key), "screws_share_%zu_adj", i);

        UI_MANAGED_SUBJECT_STRING_N(s.name[i], s.name_bufs[i], kNameBufSize, "", name_key,
                                    s.manager);
        UI_MANAGED_SUBJECT_STRING_N(s.z[i], s.z_bufs[i], kZBufSize, "", z_key, s.manager);
        UI_MANAGED_SUBJECT_STRING_N(s.adj[i], s.adj_bufs[i], kAdjBufSize, "", adj_key, s.manager);
    }

    s.initialized = true;

    // Self-register cleanup so subjects die before lv_deinit() (mandatory
    // pattern — see StaticSubjectRegistry docs).
    StaticSubjectRegistry::instance().register_deinit("ScrewsTiltShareOverlay",
                                                      []() { deinit_share_subjects(); });

    spdlog::debug("[ScrewsTiltShare] Subjects initialized ({} rows)",
                  ScrewsTiltShareOverlay::kMaxRows);
}

/// Push one result set into the row subjects; returns the row count rendered.
int publish_rows(const std::vector<ScrewTiltResult>& results) {
    auto& s = share_subjects();
    const size_t rows = std::min(results.size(), ScrewsTiltShareOverlay::kMaxRows);

    for (size_t i = 0; i < ScrewsTiltShareOverlay::kMaxRows; i++) {
        if (i >= rows) {
            lv_subject_set_string(&s.name[i], "");
            lv_subject_set_string(&s.z[i], "");
            lv_subject_set_string(&s.adj[i], "");
            continue;
        }

        const auto& screw = results[i];
        char z_text[kZBufSize];
        std::snprintf(z_text, sizeof(z_text), "Z %s", format_screw_share_z(screw).c_str());

        lv_subject_set_string(&s.name[i], screw.display_name().c_str());
        lv_subject_set_string(&s.z[i], z_text);
        lv_subject_set_string(&s.adj[i],
                              format_screw_share_adjustment(screw, lv_tr("Base")).c_str());
    }

    // Set the count LAST: it drives the <repeat> expansion, and the rebuilt
    // rows read the row subjects as they are created.
    lv_subject_set_int(&s.count, static_cast<int>(rows));
    return static_cast<int>(rows);
}

} // namespace

bool ScrewsTiltShareOverlay::open(std::vector<ScrewTiltResult> results) {
    if (is_visible()) {
        return false;
    }
    results_ = std::move(results);
    share_text_ = build_screws_tilt_share_text(results_);
    init_share_subjects();
    const int rows = publish_rows(results_);
    spdlog::debug("[ScrewsTiltShare] Showing {} of {} screws, payload {} bytes", rows,
                  results_.size(), share_text_.size());
    return show(lv_screen_active());
}

void ScrewsTiltShareOverlay::before_show() {
    lv_obj_t* root = get_root();
    // The panel's size is known only once it is laid out, and changes with the orientation.
    lv_obj_add_event_cb(root, fit_qr_cb, LV_EVENT_SIZE_CHANGED, this);
    fit_qr();
}

void ScrewsTiltShareOverlay::on_activate() {
    OverlayBase::on_activate();
    fit_qr();
}

void ScrewsTiltShareOverlay::fit_qr_cb(lv_event_t* e) {
    if (auto* self = static_cast<ScrewsTiltShareOverlay*>(lv_event_get_user_data(e))) {
        self->fit_qr();
    }
}

void ScrewsTiltShareOverlay::fit_qr() {
    lv_obj_t* root = get_root();
    lv_obj_t* content = root ? lv_obj_find_by_name(root, "overlay_content") : nullptr;
    lv_obj_t* frame = root ? lv_xml_component_get_slot(root, "qr") : nullptr;
    if (!content || !frame || share_text_.empty()) {
        return;
    }
    lv_obj_update_layout(content);
    const int32_t w = lv_obj_get_content_width(content);
    const int32_t h = lv_obj_get_content_height(content);
    if (w <= 0 || h <= 0) {
        return;
    }
    // Beside the rows the code takes what the height leaves under its hint; stacked under
    // them it takes about half the width. Either way a scannable size.
    const bool stacked = h > w;
    const int32_t target = stacked ? LV_CLAMP(110, w / 2, 260) : LV_CLAMP(110, h - 56, 200);
    const int32_t size = helix::ui::qr_size_snapped_to_modules(share_text_, target);
    if (lv_obj_get_child_count(frame) == 1 &&
        lv_obj_get_width(lv_obj_get_child(frame, 0)) == size) {
        return;
    }
    lv_obj_clean(frame);
    helix::ui::create_qr_code(root, share_text_, size, "ScrewsTiltShare");
    // DECLARATIVE_OK: the hint under the code wraps at the code's width, which is measured.
    if (lv_obj_t* part = lv_obj_find_by_name(root, "share_qr_part")) {
        lv_obj_set_width(part, size);
    }
}

} // namespace helix::ui
