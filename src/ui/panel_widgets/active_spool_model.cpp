// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_spool_model.h"

#include "ams_state.h"
#include "core/subject.h"
#include "filament_display_name.h"
#include "lane_translation.h"
#include "spool_remaining_format.h"
#include "spoolman_manager.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"

#include <string>

namespace helix::active_spool_model {

namespace {

Subject s_loaded; ///< 1 while a spool is active
// The wide row's three text lines. An empty brand or weight line hides.
Subject s_material;
char s_material_buf[64];
Subject s_brand;
char s_brand_buf[128];
Subject s_has_brand;
Subject s_weight;
char s_weight_buf[32];
Subject s_has_weight;

WidgetSubjects s_subjects{"ActiveSpoolModelSubjects"};

} // namespace

void init_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_INT(s_loaded, 0, "active_spool_loaded", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_material, s_material_buf, "", "active_spool_material",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_brand, s_brand_buf, "", "active_spool_brand", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_has_brand, 0, "active_spool_has_brand", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_weight, s_weight_buf, "", "active_spool_weight", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_has_weight, 0, "active_spool_has_weight", s_subjects);
    });
}

Spool refresh() {
    Spool spool;
    // Use ActiveMaterialProvider which checks AMS backend first, then external spool
    spool.active = get_active_material();
    if (spool.active) {
        auto& ams = AmsState::instance();
        AmsBackend* backend = ams.get_backend();
        if (backend && backend->is_filament_loaded()) {
            const int current = backend->get_current_slot();
            if (current >= 0)
                spool.source = backend->get_slot_info(current);
        } else {
            spool.source = ams.get_external_spool_info();
        }
    }

    // The subjects die with the rest at teardown; a refresh after them writes nothing.
    if (!s_loaded.is_live())
        return spool;

    const bool has_spool = spool.active.has_value();
    // With no spool the component shows its own "No Spool" line in place of the
    // material, which re-translates itself.
    lv_subject_set_string(&s_material, has_spool ? spool.active->material_name.c_str() : "");

    std::string brand_color;
    if (has_spool && spool.source) {
        // Same precedence as the AMS "currently loaded" card. Spoolman keeps
        // vendor and filament name out of SlotInfo on purpose (see
        // filament_display_name.h), so a Spoolman-linked lane on a backend
        // that reports no brand of its own -- AFC -- can only be named
        // through the identity cache.
        const auto identity = SpoolmanManager::find_identity(spool.source->spoolman_id);
        const auto parts =
            resolve_filament_label_parts(*spool.source, identity ? &*identity : nullptr,
                                         ams::slot_color_name(spool.source->color_rgb));
        // The material has its own row above this one, so it is joined out.
        brand_color = compose_filament_label(parts.brand, parts.name, "");
    }
    lv_subject_set_string(&s_brand, brand_color.c_str());
    lv_subject_set_int(&s_has_brand, brand_color.empty() ? 0 : 1);

    std::string weight;
    if (has_spool && spool.source && spool.source->total_weight_g > 0) {
        weight =
            format_spool_remaining(spool.source->remaining_weight_g, spool.source->total_weight_g);
    }
    lv_subject_set_string(&s_weight, weight.c_str());
    lv_subject_set_int(&s_has_weight, weight.empty() ? 0 : 1);

    lv_subject_set_int(&s_loaded, has_spool ? 1 : 0);
    return spool;
}

} // namespace helix::active_spool_model
