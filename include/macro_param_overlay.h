// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/breakpoint.h"
#include "core/static_panel_registry.h"
#include "macro_param_defaults.h"
#include "macro_params.h"
#include "overlay_base.h"

#include <functional>
#include <map>
#include <memory>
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

/// Prompts for macro parameter values before execution, with a labeled text field per
/// detected parameter. One or two fields are a dialog where a dialog and the keyboard
/// both fit the screen (fits_dialog()); more fields, and save mode, are a slide-in panel.
/// Run (or Save in save mode) answers; leaving either shape any other way leaves the
/// question unanswered, and what was typed is dropped. A callback runs once, after the
/// prompt has started closing.
class MacroParamOverlay : public OverlayBase {
  public:
    /// The most fields the dialog shape holds.
    static constexpr size_t kMaxDialogFields = 2;

    MacroParamOverlay();
    ~MacroParamOverlay() override;

    /// Whether a run prompt of @p fields text fields is a dialog on a @p tier screen. The
    /// keyboard takes the lower half: on the two smallest tiers the other half cannot
    /// hold a dialog's title, fields and buttons together.
    [[nodiscard]] static bool fits_dialog(size_t fields, UiBreakpoint tier);

    /// The dialog or the page's root asking now; nullptr when neither is open.
    [[nodiscard]] lv_obj_t* surface() const;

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
    /// @return false when a prompt is already open or could not be built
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

    /// Close whichever shape is open, unanswered. No-op when none is.
    void dismiss();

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
    /// The dialog shape.
    class Dialog;
    friend class Dialog;
    std::unique_ptr<Dialog> dialog_;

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
    /// Close the shape on screen, then run @p answer.
    void close_then(const char* tag, std::function<void()> answer);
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
