// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"
#include "form_panel_overlay.h"
#include "subject_managed_panel.h"

#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace helix::ui {

/// What the New Filament form holds. Temperatures are Celsius, as a filament stores them.
struct NewFilamentDraft {
    std::string brand;
    std::string name;
    std::string material;
    int nozzle_min = 0;
    int nozzle_max = 0;
    int bed_min = 0;
    int bed_max = 0;
    float density = 0;

    [[nodiscard]] auto tied() const {
        return std::tie(brand, name, material, nozzle_min, nozzle_max, bed_min, bed_max, density);
    }
    bool operator==(const NewFilamentDraft& o) const {
        return tied() == o.tied();
    }
    bool operator!=(const NewFilamentDraft& o) const {
        return !(*this == o);
    }
};

/**
 * A filament neither the catalog nor Spoolman lists, typed into a slide-in panel. Use
 * Filament hands it to the opener; nothing is written here.
 */
class NewFilamentOverlay : public FormPanelOverlay {
  public:
    /// Offered the filled-in form. True = taken, the panel closes.
    using AddCallback = std::function<bool(const NewFilamentDraft&)>;

    NewFilamentOverlay();
    ~NewFilamentOverlay() override;

    /// @p materials are the ones offered. @p brand and @p material prefill the form; an empty
    /// or unlisted material takes the first one.
    bool open(lv_obj_t* parent, std::string brand, std::string material,
              std::vector<std::string> materials, AddCallback on_add);

    [[nodiscard]] const char* get_name() const override {
        return "New Filament";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "new_filament_overlay";
    }
    /// A form: its fields live only in the widgets, so every open builds a fresh tree.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void init_subjects() override;
    void register_callbacks() override;
    HELIX_KIND_TAG(NewFilamentOverlay)

  protected:
    void before_show() override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    [[nodiscard]] NewFilamentDraft read_form() const;
    void apply_material(const std::string& material);
    void handle_material_changed();
    void handle_save();

    AddCallback on_add_;
    SubjectManager subjects_;
    helix::Subject brand_error_subject_{};
    std::string opening_brand_;
    std::string opening_material_;
    std::vector<std::string> materials_;
    std::string material_;
    float density_ = 0;
    NewFilamentDraft baseline_;
};

} // namespace helix::ui
