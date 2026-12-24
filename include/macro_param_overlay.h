// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/static_panel_registry.h"
#include "macro_param_defaults.h"
#include "macro_params.h"
#include "overlay_base.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace helix {

/// The hint an empty field for @p param shows: its literal default, a translated
/// "Printer default" when the macro computes its own, or the parameter name when
/// it has no default.
[[nodiscard]] std::string macro_param_placeholder(const MacroParam& param);

/// Callback invoked when user confirms macro execution with parameters
using MacroExecuteCallback = std::function<void(const MacroParamResult& result)>;

/// Callback invoked when the user saves a macro's default parameters
using MacroParamSaveCallback = std::function<void(const MacroParamDefaultRecord& record)>;

/// Slide-in panel that prompts for macro parameter values before execution.
/// Dynamically creates labeled textarea fields for each detected parameter. The
/// header action (Run, or Save in save mode) answers; Back leaves the question
/// unanswered, and what was typed is dropped. A callback runs once, after the panel
/// has started closing, and is dropped when the panel closes any other way.
class MacroParamOverlay : public OverlayBase {
  public:
    MacroParamOverlay() = default;

    const char* get_name() const override {
        return "Macro Parameters";
    }
    const char* xml_component() const override {
        return "macro_param_overlay";
    }
    /// The fields are built for each open.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void register_callbacks() override;
    HELIX_KIND_TAG(MacroParamOverlay)

    /// Open the panel for a specific macro with its detected parameters.
    /// @param parent Parent object (usually lv_screen_active())
    /// @param macro_name Display name for the subtitle
    /// @param params Detected parameters with defaults
    /// @param on_execute Called when user clicks Run with collected values
    /// @param prefill Values typed into the fields of the parameters they name. They
    ///        are sent on Run unless the user clears them.
    /// @return false when the panel is already open or could not be built
    bool show_for_macro(lv_obj_t* parent, const std::string& macro_name,
                        const std::vector<MacroParam>& params, MacroExecuteCallback on_execute,
                        const std::map<std::string, std::string>& prefill = {});

    /// Open the panel for a macro with unknown parameters (raw text input).
    /// @param parent Parent object (usually lv_screen_active())
    /// @param macro_name Display name for the subtitle
    /// @param on_execute Called when user clicks Run with parsed KEY=VALUE pairs
    /// @param prefill KEY=VALUE pairs the text starts with
    bool show_for_unknown_params(lv_obj_t* parent, const std::string& macro_name,
                                 MacroExecuteCallback on_execute,
                                 const std::map<std::string, std::string>& prefill = {});

    /// Open the panel in save mode: same field list as show_for_macro(),
    /// prefilled with @p record's values, titled "Default Parameters", action
    /// "Save", plus an "Ask for parameters" toggle below the fields.
    /// Saving hands the filled record to @p on_save; the macro is NOT run.
    /// Empty @p params (an UNKNOWN macro) edits the free-form KEY=VALUE text
    /// show_for_unknown_params() runs with instead of a field list.
    bool show_for_defaults(lv_obj_t* parent, const std::string& macro_name,
                           const std::vector<MacroParam>& params,
                           const MacroParamDefaultRecord& record, MacroParamSaveCallback on_save);

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }
    /// Every close, answered or not, drops what the panel was asked: the callbacks and
    /// the widget pointers.
    void on_dismissed() override;
    void on_ui_destroyed() override;

  private:
    std::string macro_name_;
    std::vector<MacroParam> params_;
    std::map<std::string, std::string> prefill_; ///< Initial field text, by parameter name
    MacroExecuteCallback on_execute_;
    MacroParamSaveCallback on_save_; ///< Save-mode primary action; runs nothing.
    /// textareas_[i] is params_[i]'s field, nullptr when it could not be built.
    std::vector<lv_obj_t*> textareas_;
    bool raw_mode_ = false;            ///< True when showing raw text input (UNKNOWN macros)
    lv_obj_t* raw_textarea_ = nullptr; ///< Textarea for raw param input
    bool save_mode_ = false;           ///< True when editing saved defaults, not running.

    bool open(lv_obj_t* parent);
    /// One panel at a time: a second request while it is open is refused.
    static bool refuse_second_open(const std::string& macro_name);
    /// Warns about the first number_required field without a whole number and returns true.
    bool refuse_missing_number() const;
    void populate_param_fields();
    MacroParamResult collect_values() const;
    /// Raw mode: warns about the first token that is not KEY=VALUE and returns
    /// true, so Run and Save refuse instead of dropping what the user typed.
    bool refuse_unparsed_raw_text() const;
    void on_run_clicked();
    void on_save_clicked();
};

/**
 * @brief The one MacroParamOverlay every surface that prompts for parameters shares
 *
 * Home controls and the filament router raise this instance. A lazy_global, so
 * it lives for the printer session and StaticPanelRegistry frees it with the
 * panels.
 *
 * The callback runs while the asking surface may have left the screen (the panel
 * covers it), so a caller whose object can die before Run routes through an
 * AsyncLifetimeGuard token; a screen-scoped token expires when the panel covers
 * its screen, so it takes the object-scoped one.
 */
MacroParamOverlay& get_macro_param_overlay();

} // namespace helix
