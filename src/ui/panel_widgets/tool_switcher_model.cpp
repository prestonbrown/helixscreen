// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_switcher_model.h"

#include "core/subject.h"
#include "helix_psram_attr.h"
#include "subject_managed_panel.h"
#include "tool_picker.h"
#include "widget_subjects.h"

namespace helix::tool_switcher_model {

namespace {

HELIX_PSRAM_BSS Subject s_change_blocked;
HELIX_PSRAM_BSS Subject s_park_supported;
HELIX_PSRAM_BSS Subject s_feeder_supported;
HELIX_PSRAM_BSS Subject s_rail_heads;
HELIX_PSRAM_BSS Subject s_detail_slots;
WidgetSubjects s_subjects{"ToolSwitcherModelSubjects"};

void set_if_changed(lv_subject_t* subject, int value) {
    if (lv_subject_get_int(subject) != value) {
        lv_subject_set_int(subject, value);
    }
}

} // namespace

void init_subjects() {
    s_subjects.ensure_init([] {
        s_change_blocked.init_int(0);
        s_subjects.publish("tool_switcher_change_blocked", &s_change_blocked);
        s_park_supported.init_int(0);
        s_subjects.publish("tool_switcher_park_supported", &s_park_supported);
        s_feeder_supported.init_int(0);
        s_subjects.publish("tool_switcher_feeder_supported", &s_feeder_supported);
        s_rail_heads.init_int(0);
        s_subjects.publish("tool_switcher_rail_heads", &s_rail_heads);
        s_detail_slots.init_int(0);
        s_subjects.publish("tool_switcher_detail_slots", &s_detail_slots);
    });
}

void set_change_blocked(bool blocked) {
    init_subjects();
    set_if_changed(&s_change_blocked, blocked ? 1 : 0);
}

void refresh_action_support() {
    init_subjects();
    const ToolSwitcherActions actions = ui::tool_switcher_actions_offered();
    set_if_changed(&s_park_supported, actions.park ? 1 : 0);
    set_if_changed(&s_feeder_supported, actions.feeder ? 1 : 0);
}

void set_slots(int rail_heads, int detail_slots) {
    init_subjects();
    set_if_changed(&s_rail_heads, rail_heads);
    set_if_changed(&s_detail_slots, detail_slots);
}

int rail_heads() {
    return s_subjects.initialized() ? lv_subject_get_int(&s_rail_heads) : 0;
}

bool park_supported() {
    return s_subjects.initialized() && lv_subject_get_int(&s_park_supported) != 0;
}

bool feeder_supported() {
    return s_subjects.initialized() && lv_subject_get_int(&s_feeder_supported) != 0;
}

} // namespace helix::tool_switcher_model
