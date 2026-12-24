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

namespace helix::ui {

class ColorPickerModal;

/// What the new filament form holds. Temperatures are Celsius, as a filament stores them.
struct NewFilamentDraft {
    std::string material;
    std::string name;
    std::string color_hex;
    std::string color_name;
    int nozzle_min = 0;
    int nozzle_max = 0;
    int bed_min = 0;
    int bed_max = 0;
    double density = 0;
    double weight = 0;
    double spool_weight = 0;

    [[nodiscard]] auto tied() const {
        return std::tie(material, name, color_hex, color_name, nozzle_min, nozzle_max, bed_min,
                        bed_max, density, weight, spool_weight);
    }
    bool operator==(const NewFilamentDraft& o) const {
        return tied() == o.tied();
    }
    bool operator!=(const NewFilamentDraft& o) const {
        return !(*this == o);
    }
};

/**
 * The spool wizard's "new filament" form as a slide-in panel. Nothing reaches the wizard
 * until Save; the wizard decides whether the filament is acceptable (a duplicate is refused
 * and the panel stays open with what was typed).
 */
class NewFilamentOverlay : public FormPanelOverlay {
  public:
    /// Offered the filled-in form. True = taken, the panel closes.
    using AddCallback = std::function<bool(const NewFilamentDraft&)>;

    NewFilamentOverlay();
    ~NewFilamentOverlay() override;

    bool open(lv_obj_t* parent, AddCallback on_add);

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
    void on_deactivating(DeactivateReason reason) override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    [[nodiscard]] NewFilamentDraft read_form() const;
    void apply_material(const std::string& material);
    void set_color(const std::string& hex, const std::string& name);
    void handle_material_changed();
    void handle_pick_color();
    void handle_save();

    AddCallback on_add_;
    SubjectManager subjects_;
    helix::Subject material_error_subject_{};
    helix::Subject color_error_subject_{};
    std::string material_;
    std::string color_hex_;
    std::string color_name_;
    double density_ = 0;
    NewFilamentDraft baseline_;
    std::unique_ptr<ColorPickerModal> color_picker_;
};

} // namespace helix::ui
