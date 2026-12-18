// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_sensor_rows.h
 * @brief The row subjects behind a list of sensor_row components
 *
 * sensor_row.xml binds sensor_<slug>_row_<field>_<i> and sensor_<slug>_row_count. A
 * SensorRows owns those subjects for one slug and fills them from plain SensorRowView data;
 * what a row's edits do is the subclass's: Settings > Sensors edits a SensorManager
 * (SensorRowSection), the filament path's readout enables a path sensor.
 *
 * @threading Main thread only
 */

#pragma once

#include "core/subject.h"
#include "sensor_manager.h"
#include "subject_managed_panel.h"

#include <memory>
#include <string>
#include <vector>

namespace helix::settings {

/**
 * @brief The row subjects of one list of sensor rows.
 *
 * Owns sensor_<slug>_row_<field>_<i> for every row it has ever shown, plus
 * sensor_<slug>_row_count. Subjects grow on demand and are never shrunk while the rows
 * live, so a `<repeat>` rebuild never binds a dead subject; they register with the
 * SubjectManager passed in and deinit with it, which must therefore be destroyed before
 * this object.
 *
 * Edits arrive from sensor_row's callbacks with user_data "<slug>:<i>" and go to the rows
 * of that slug (register_row_callbacks()).
 */
class SensorRows {
  public:
    SensorRows(std::string slug, SubjectManager& subjects);
    virtual ~SensorRows();
    SensorRows(const SensorRows&) = delete;
    SensorRows& operator=(const SensorRows&) = delete;

    [[nodiscard]] const std::string& slug() const {
        return slug_;
    }

    /// Write @p views into the row subjects, growing them first, then set the row count.
    void fill(const std::vector<sensors::SensorRowView>& views);

    /// Rows the last fill() listed.
    [[nodiscard]] size_t row_count() const {
        return slots_.size();
    }

    /// The user picked option @p option in row @p row's role dropdown.
    virtual void pick_role(size_t row, int option);
    /// The user flipped row @p row's toggle (Enabled or Invert, per the row).
    virtual void set_toggle(size_t row, bool on);

    /// The live rows for @p slug, or nullptr.
    [[nodiscard]] static SensorRows* find(const std::string& slug);

    /// sensor_row's role and toggle callbacks, which reach the rows of the event's slug.
    static void register_row_callbacks();

  protected:
    struct Slot {
        std::string klipper_name;
        sensors::RowToggle toggle = sensors::RowToggle::None;
    };
    /// What row @p row shows, or nullptr past the last fill().
    [[nodiscard]] const Slot* slot(size_t row) const {
        return row < slots_.size() ? &slots_[row] : nullptr;
    }

  private:
    struct Row;

    void grow(size_t rows);

    SubjectManager& subjects_;
    std::string slug_;
    std::string count_id_;
    helix::Subject count_{};
    std::vector<std::unique_ptr<Row>> rows_;
    std::vector<Slot> slots_;
};

} // namespace helix::settings
