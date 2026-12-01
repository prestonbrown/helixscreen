// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

/// Web Setup's settings API (docs/devel/plans/2026-11-30-web-setup-design.md,
/// "Phase 2: every int/bool setting, generically").
///
/// What the browser shows is what the device's Settings pages declare: the
/// groups, pages, order, labels, descriptions, kinds, slider bounds, dropdown
/// options and visibility are read from `ui_xml/settings*.xml` at request time.
/// C++ holds only what XML cannot say: for each row, the function its callback
/// runs (and, for a row bound to no subject, how to read its value), and the rows
/// kept off the browser with the reason.
namespace helix::web_setup {

enum class SettingKind { Toggle, Range, Choice };

/// One setting row as a Settings page declares it, in hub order.
struct XmlSettingRow {
    std::string group;       ///< "screen", "printer", "helixscreen" (hub setting_group)
    std::string group_title; ///< The hub group header's English title
    std::string page;        ///< The page component (`ui_xml/<page>.xml`)
    std::string section;     ///< The page's English title
    std::string row;         ///< The row's name
    SettingKind kind = SettingKind::Toggle;
    std::string label;
    std::string description;
    /// The subject the row binds: a toggle's `subject`, a slider's `value_subject`,
    /// a dropdown's `bind_selected`; "" when it binds none.
    std::string subject;
    std::string options;         ///< Dropdown options, '\n'-separated English keys
    std::string options_subject; ///< Dropdown `bind_options` string subject, "" when none
    std::string min, max, value_format;
    /// The row is not offered while any of these lv_xml_expr expressions is nonzero:
    /// its hide bindings, its `disabled` subject, "1" for a row hidden with nothing
    /// to show it.
    std::vector<std::string> hidden_when;
};

/// A hub row and the Settings page it opens ("" for a page that is not a list of
/// settings, such as the printer manager or plugins).
struct HubPage {
    const char* hub_row;
    const char* page;
};
const std::vector<HubPage>& hub_pages();

/// Every setting row on the hub's pages, in the hub's order, from the XML @p read
/// returns for a component stem. Rows of a component that extends a setting row
/// (display_sleep_row) take its view's attributes, `$prop`s resolved.
std::vector<XmlSettingRow>
scan_settings_rows(const std::function<std::optional<std::string>(const std::string& stem)>& read);

/// What a browser change of one row runs: the same function its XML callback runs.
struct SettingAction {
    const char* row;
    /// The setting's json path: the wire id.
    const char* key;
    /// Called with what the callback receives: 0/1 for a toggle, the slider value,
    /// the dropdown's selected index.
    void (*set)(int value);
    /// The value the row shows; null reads the row's bound subject.
    int (*get)();
};
const std::vector<SettingAction>& setting_actions();

/// A row, or a whole page, kept off the browser, and why.
struct ExcludedRow {
    const char* name; ///< A row name, or a page component for every row on it
    const char* reason;
};
const std::vector<ExcludedRow>& excluded_rows();

/// The XML of a component stem as the app loads it (ui_xml/, then ui_xml/components/).
std::optional<std::string> read_ui_xml(const std::string& stem);

/// The largest number of values one POST may carry.
inline constexpr size_t kMaxSettingValues = 64;

/**
 * @brief The settings routes, run on the UI thread (same handoff as the layout routes).
 *
 * All or nothing: every value of a POST is checked against its row before any
 * action runs. One-deep revert of the values the last POST replaced.
 */
class SettingsEndpoint {
  public:
    struct Env {
        std::function<std::optional<std::string>(const std::string& stem)> read_xml;
        const std::vector<SettingAction>* actions = nullptr;
        const std::vector<ExcludedRow>* excluded = nullptr;
        /// The screen's language for an English string (lv_tr in the app).
        std::function<std::string(const std::string&)> translate;
        /// An lv_xml_expr expression's value, nullopt when it cannot be evaluated.
        std::function<std::optional<int>(const std::string& expr)> evaluate;
        std::function<std::optional<int>(const std::string& subject)> subject_int;
        std::function<std::optional<std::string>(const std::string& subject)> subject_string;
        /// Run before rows are read: publishes the lists that can change while the app
        /// runs (screensavers per board and language, sound themes, output devices).
        std::function<void()> refresh;
    };

    explicit SettingsEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return !revert_.empty();
    }

  private:
    /// A row the browser is offered now: scanned, acted on, not excluded, not hidden.
    struct Offered {
        XmlSettingRow xml;
        const SettingAction* action;
        std::vector<std::string> options; ///< Choice: English option keys
        int min = 0, max = 0;
    };
    std::vector<Offered> offered();
    int read(const Offered& o) const;
    SetupReply get_settings();
    SetupReply apply(const std::string& body);
    SetupReply revert();
    struct Change {
        std::string key;
        const SettingAction* action;
        SettingKind kind;
        int value;
        std::string subject;
    };
    SetupReply run(const std::vector<Change>& changes);

    Env env_;
    /// Values the last POST replaced, in the order it set them.
    std::vector<Change> revert_;
};

/// The endpoint's Env in the app: files from the asset root, lv_tr, the XML
/// engine's expression evaluator and global subjects. UI thread.
SettingsEndpoint::Env app_settings_env();

} // namespace helix::web_setup
