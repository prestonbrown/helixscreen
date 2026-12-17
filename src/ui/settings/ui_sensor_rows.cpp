// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_sensor_rows.cpp
 * @brief SensorRows: the sensor_row subjects of one slug
 */

#include "ui_sensor_rows.h"

#include "ui_callback_helpers.h"

#include "core/subject.h"
#include "ui/ui_widget_helpers.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace helix::settings {

using helix::ui::event_checked;
using helix::ui::event_selected;
using sensors::SensorRowView;

namespace {

/// The subjects of one row, in sensor_row's sensor_<slug>_row_<field>_<i> naming.
enum RowField : uint8_t {
    kName,
    kDetail,
    kHasDetail,
    kState,
    kHasState,
    kAlert,
    kRole,
    kHasRole,
    kRoleSet,
    kHeldRole,
    kHasHeldRole,
    kToggleKind,
    kToggle,
    kHasNext,
    kRowFieldCount
};

constexpr size_t kNameLen = 96;
constexpr size_t kStateLen = 48;

struct RowFieldSpec {
    const char* name;
    int8_t initial;      ///< int fields only
    uint8_t buf_len;     ///< string fields: buffer size; 0 for an int field
    uint16_t buf_offset; ///< string fields: offset into Row::bufs
};

constexpr RowFieldSpec kRowFields[kRowFieldCount] = {
    {"name", 0, kNameLen, 0},   {"detail", 0, kNameLen, kNameLen},
    {"has_detail", 0, 0, 0},    {"state", 0, kStateLen, 2 * kNameLen},
    {"has_state", 0, 0, 0},     {"alert", 0, 0, 0},
    {"role", -1, 0, 0},         {"has_role", 0, 0, 0},
    {"role_set", 0, 0, 0},      {"held_role", 0, kStateLen, 2 * kNameLen + kStateLen},
    {"has_held_role", 0, 0, 0}, {"toggle_kind", 0, 0, 0},
    {"toggle", 0, 0, 0},        {"has_next", 0, 0, 0},
};

/// The order fill() writes a row's subjects in.
constexpr uint8_t kRowFillOrder[kRowFieldCount] = {
    kName,    kDetail, kHasDetail, kState,       kHasState,   kAlert,  kHasRole,
    kRoleSet, kRole,   kHeldRole,  kHasHeldRole, kToggleKind, kToggle, kHasNext};

} // namespace

struct SensorRows::Row {
    std::string ids[kRowFieldCount];
    helix::Subject subjects[kRowFieldCount]{};
    char bufs[2 * kNameLen + 2 * kStateLen]{};
};

namespace {

std::vector<SensorRows*>& live_sections() {
    static std::vector<SensorRows*> sections;
    return sections;
}

void set_if_changed(helix::Subject& subject, int value) {
    if (lv_subject_get_int(&subject) != value) {
        lv_subject_set_int(&subject, value);
    }
}

void set_if_changed(helix::Subject& subject, const char* value) {
    if (std::strcmp(lv_subject_get_string(&subject), value) != 0) {
        lv_subject_set_string(&subject, value);
    }
}

/// The section and row a sensor_row event belongs to: user_data is "<slug>:<row>".
SensorRows* section_for_event(lv_event_t* e, size_t& row) {
    const char* arg = static_cast<const char*>(lv_event_get_user_data(e));
    if (!arg) {
        return nullptr;
    }
    const std::string key(arg);
    const auto colon = key.rfind(':');
    if (colon == std::string::npos) {
        return nullptr;
    }
    row = static_cast<size_t>(std::atoi(key.c_str() + colon + 1));
    return SensorRows::find(key.substr(0, colon));
}

} // namespace

SensorRows::SensorRows(std::string slug, SubjectManager& subjects)
    : subjects_(subjects), slug_(std::move(slug)), count_id_("sensor_" + slug_ + "_row_count") {
    UI_MANAGED_SUBJECT_INT(count_, 0, count_id_.c_str(), subjects_);
    live_sections().push_back(this);
}

SensorRows::~SensorRows() {
    auto& sections = live_sections();
    sections.erase(std::remove(sections.begin(), sections.end(), this), sections.end());
}

SensorRows* SensorRows::find(const std::string& slug) {
    for (auto* section : live_sections()) {
        if (section->slug_ == slug) {
            return section;
        }
    }
    return nullptr;
}

void SensorRows::grow(size_t rows) {
    while (rows_.size() < rows) {
        auto row = std::make_unique<Row>();
        const std::string prefix = "sensor_" + slug_ + "_row_";
        const std::string suffix = "_" + std::to_string(rows_.size());
        for (size_t f = 0; f < kRowFieldCount; ++f) {
            const RowFieldSpec& spec = kRowFields[f];
            std::string& id = row->ids[f];
            id.reserve(prefix.size() + std::strlen(spec.name) + suffix.size());
            id.append(prefix).append(spec.name).append(suffix);
            helix::Subject& subject = row->subjects[f];
            // UI_MANAGED_SUBJECT_INT/STRING, written once for every field.
            const bool is_string = spec.buf_len != 0;
            if (is_string) {
                subject.init_string(row->bufs + spec.buf_offset, nullptr, spec.buf_len, "");
            } else {
                subject.init_int(spec.initial);
            }
            helix::xml::register_subject_in_current_scope(id.c_str(), &subject);
            subjects_.register_subject(&subject, id.c_str());
            HELIX_SUBJECT_DEBUG_REGISTER(&subject, id.c_str(),
                                         is_string ? LV_SUBJECT_TYPE_STRING : LV_SUBJECT_TYPE_INT);
        }
        rows_.push_back(std::move(row));
    }
}

void SensorRows::fill(const std::vector<SensorRowView>& views) {
    slots_.clear();
    // Grow before the count moves: the <repeat> rebuild it triggers binds by name.
    grow(views.size());
    for (size_t k = 0; k < views.size(); ++k) {
        const SensorRowView& view = views[k];
        Row& row = *rows_[k];
        slots_.push_back({view.klipper_name, view.toggle});
        // A role that is not offered selects unset_role_dropdown's trailing "-",
        // one past the offered roles, and a held one also shows as text.
        const bool role_set = view.selected_role >= 0;
        const bool held = !role_set && !view.held_role_label.empty();
        int ints[kRowFieldCount] = {};
        ints[kHasDetail] = view.detail.empty() ? 0 : 1;
        ints[kHasState] = view.state.empty() ? 0 : 1;
        ints[kAlert] = view.alert ? 1 : 0;
        ints[kHasRole] = view.role_count == 0 ? 0 : 1;
        ints[kRoleSet] = role_set ? 1 : 0;
        ints[kRole] = role_set ? view.selected_role : static_cast<int>(view.role_count);
        ints[kHasHeldRole] = held ? 1 : 0;
        ints[kToggleKind] = static_cast<int>(view.toggle);
        ints[kToggle] = view.toggle_value ? 1 : 0;
        ints[kHasNext] = k + 1 < views.size() ? 1 : 0;
        const char* strings[kRowFieldCount] = {};
        strings[kName] = view.name.c_str();
        strings[kDetail] = view.detail.c_str();
        strings[kState] = view.state.c_str();
        strings[kHeldRole] = held ? view.held_role_label.c_str() : "";
        for (const uint8_t f : kRowFillOrder) {
            if (kRowFields[f].buf_len != 0) {
                set_if_changed(row.subjects[f], strings[f]);
            } else {
                set_if_changed(row.subjects[f], ints[f]);
            }
        }
    }
    set_if_changed(count_, static_cast<int>(views.size()));
}

void SensorRows::pick_role(size_t /*row*/, int /*option*/) {}

void SensorRows::set_toggle(size_t /*row*/, bool /*on*/) {}

void SensorRows::register_row_callbacks() {
    register_xml_callbacks({
        {"on_sensor_row_role_changed",
         [](lv_event_t* e) {
             size_t row = 0;
             if (auto* rows = section_for_event(e, row)) {
                 rows->pick_role(row, event_selected(e));
             }
         }},
        {"on_sensor_row_toggle_changed",
         [](lv_event_t* e) {
             size_t row = 0;
             if (auto* rows = section_for_event(e, row)) {
                 rows->set_toggle(row, event_checked(e));
             }
         }},
    });
}

} // namespace helix::settings
