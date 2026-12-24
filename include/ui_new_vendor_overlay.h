// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"
#include "form_panel_overlay.h"
#include "subject_managed_panel.h"

#include <functional>
#include <string>

namespace helix::ui {

/**
 * The spool wizard's "new vendor" form as a slide-in panel: a name and an optional
 * website, and Save. Nothing reaches the wizard until Save; the wizard decides whether
 * the vendor is acceptable (a duplicate name is refused and the panel stays open with
 * what was typed).
 */
class NewVendorOverlay : public FormPanelOverlay {
  public:
    /// Offered the trimmed-or-not name and the website. True = taken, the panel closes.
    using AddCallback = std::function<bool(const std::string& name, const std::string& url)>;

    /// Open the panel on @p parent.
    bool open(lv_obj_t* parent, AddCallback on_add);

    [[nodiscard]] const char* get_name() const override {
        return "New Vendor";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "new_vendor_overlay";
    }
    /// A form: its fields live only in the widgets, so every open builds a fresh tree.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void init_subjects() override;
    void register_callbacks() override;
    HELIX_KIND_TAG(NewVendorOverlay)

  protected:
    void before_show() override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    [[nodiscard]] std::string field_text(const char* name) const;
    void handle_name_changed();
    void handle_save();

    AddCallback on_add_;
    SubjectManager subjects_;
    helix::Subject name_ok_subject_{}; ///< 1 once the name holds a character Save can use
};

} // namespace helix::ui
