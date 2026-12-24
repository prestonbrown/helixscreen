// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_zoffset_start_macro.h
 * @brief The panel behind "Add It for Me" on Z Offset by Material: shows the line added to the
 *        print start macro between its neighbors, adds it with a backup, restarts Klipper and
 *        undoes the change when Klipper does not come back ready.
 */

#pragma once

#include "async_lifetime_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "material_z_offset_start_macro.h"
#include "overlay_base.h"
#include "setting_apply.h"
#include "subject_managed_panel.h"

#include <optional>
#include <string>
#include <utility>

namespace helix::settings {

/// Translated: the plain-language reason the page cannot add the line itself.
[[nodiscard]] std::string zoffset_start_macro_reason(material_zoffset::start_macro::Why why);

/// Whether @p now is the edit @p previewed showed: a file that moved since is never written.
[[nodiscard]] bool
zoffset_start_macro_same_edit(const material_zoffset::start_macro::Plan& previewed,
                              const material_zoffset::start_macro::Plan& now);

/// Heading and body for how the edit ended. A save the restart will pick up counts as added.
[[nodiscard]] std::pair<std::string, std::string>
zoffset_start_macro_result(const settings_apply::Result& result);

/// What the preview lists for an Add plan: the file and macro, then the new line with the
/// line above and below it.
[[nodiscard]] std::string
zoffset_start_macro_preview(const material_zoffset::start_macro::Plan& plan);

class ZOffsetStartMacroOverlay : public OverlayBase {
  public:
    enum class Page { Reading, Preview, Applying, Done };

    void init_subjects() override;
    void register_callbacks() override;

    const char* get_name() const override {
        return "Z Offset Start Macro";
    }
    const char* xml_component() const override {
        return "material_zoffset_start_macro_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    /// Add the line the preview lists; no effect outside the preview.
    void confirm();

    [[nodiscard]] Page page() const {
        return page_;
    }
    [[nodiscard]] settings_apply::SettingApplier& applier() {
        return applier_;
    }

  protected:
    void before_show() override;

  private:
    void show_page(Page page, const std::string& heading, const std::string& body);
    void on_config(std::optional<macro_edit::PrinterConfig> config);
    void finish_with(const std::string& heading, const std::string& why);
    /// The line to add by hand, for a failure message.
    [[nodiscard]] std::string by_hand() const;

    Page page_ = Page::Reading;
    uint64_t gen_ = 0; ///< a newer open drops a read under way
    std::optional<material_zoffset::start_macro::Plan> plan_;
    settings_apply::SettingApplier applier_;
    AsyncLifetimeGuard lifetime_;

    SubjectManager subjects_;
    helix::Subject page_subject_{};
    helix::Subject heading_subject_{};
    helix::Subject body_subject_{};
    char heading_buf_[96]{};
    char body_buf_[1536]{};
};

inline ZOffsetStartMacroOverlay& get_zoffset_start_macro_overlay() {
    return lazy_global<ZOffsetStartMacroOverlay>("ZOffsetStartMacroOverlay");
}

} // namespace helix::settings
