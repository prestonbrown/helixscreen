// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/bed_mesh_tile_model.h"

#include "core/subject.h"
#include "helix_psram_attr.h"
#include "subject_managed_panel.h"
#include "system/subject_registry.h"
#include "widget_subjects.h"

namespace helix::bed_mesh_tile_model {
namespace {

HELIX_PSRAM_BSS helix::Subject s_calibrating_subject{};
helix::WidgetSubjects s_subjects{"BedMeshTileModelSubjects"};

} // namespace

void init_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_INT(s_calibrating_subject, 0, "bed_mesh_tile_calibrating", s_subjects);
    });
}

bool calibrating() {
    return s_subjects.initialized() && lv_subject_get_int(s_calibrating_subject.get()) != 0;
}

void set_calibrating(bool on) {
    if (s_subjects.initialized())
        ui::set_int_if_changed(s_calibrating_subject.get(), on ? 1 : 0);
}

} // namespace helix::bed_mesh_tile_model
