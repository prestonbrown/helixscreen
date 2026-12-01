// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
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

/// Number: a value a keypad edits (`setting_value_row`), bounded and set by its NumberAction.
enum class SettingKind { Toggle, Range, Choice, Number };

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

/// A page a `setting_action_row` on a hub page opens whose rows are offered too, as a
/// section after its parent page's, hidden wherever the row that opens it is.
struct SubPage {
    const char* parent_page; ///< The hub page holding the row
    const char* action_row;  ///< The row that opens it
    const char* page;
};
const std::vector<SubPage>& sub_pages();

/// Every setting row on the hub's pages, in the hub's order, from the XML @p read
/// returns for a component stem. Rows of a component that extends a setting row
/// (display_sleep_row) take its view's attributes, `$prop`s resolved. The scan reads
/// the hub's pages and the sub_pages() they open, not any other page a row opens.
///
/// @param other_controls When set, receives "<page>#<name> (<tag>)" for each control on
///        those pages that is not one of the three setting rows (a setting_state_row, a
///        bare switch, slider, dropdown, checkbox, roller or text area), which the
///        browser cannot be offered.
std::vector<XmlSettingRow>
scan_settings_rows(const std::function<std::optional<std::string>(const std::string& stem)>& read,
                   std::vector<std::string>* other_controls = nullptr);

/// The setting rows of one page (@p page, a component stem), as scan_settings_rows reads
/// them, for an endpoint that edits what a page other than the Settings hub's declares
/// (the theme editor's property sliders). `section` is the page's title; no group.
std::vector<XmlSettingRow>
scan_page_rows(const std::function<std::optional<std::string>(const std::string& stem)>& read,
               const std::string& page);

/// The English text a page shows at the node named @p name: its own `text`, else the first
/// `text` of a node inside it. nullopt when the page or the node has none. For an endpoint
/// that shows what a page explains (a setup step) in the page's own words.
std::optional<std::string>
xml_node_text(const std::function<std::optional<std::string>(const std::string& stem)>& read,
              const std::string& page, const std::string& name);

/// A node of a page: its attributes, `$`/`${}` props left as written, and the title of the
/// `setting_group_header` of the `setting_group` around it ("" outside one).
struct XmlNode {
    std::map<std::string, std::string> attrs;
    std::string group_title;
};

/// Every node of @p page whose tag is @p tag, in document order: for an endpoint that reads
/// what a page declares about rows it builds from data (a section's role options).
std::vector<XmlNode>
xml_nodes(const std::function<std::optional<std::string>(const std::string& stem)>& read,
          const std::string& page, const std::string& tag);

/// A name a user gives something (a theme, a fan), shown as written: valid UTF-8, 1 to
/// @p max_chars code points, no control characters, DEL, or direction marks and overrides
/// (which can make a name read as another).
bool is_display_name(const std::string& name, size_t max_chars);

/// Puts a setting back as it was when it was saved; false, changing nothing, when that
/// is no longer possible (the entry it named is gone from its list).
using Restore = std::function<bool()>;

/// A number row's bounds and the functions its keypad's confirm runs. The XML says only
/// the label: the bounds and decimals are the keypad's, which C++ configures.
struct NumberAction {
    double min = 0.0;
    double max = 0.0;
    int decimals = 0;
    /// What the keypad shows after the value ("W", "/ kg"), "" for none.
    const char* unit = "";
    void (*set)(double value) = nullptr;
    double (*get)() = nullptr;
};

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
    /// What a revert puts back, saved before a change, for a row whose shown value
    /// does not say it: a list entry by its identity (saver type, theme name, PCM),
    /// raw seconds behind a preset index, settings the change also moves. Null: a
    /// revert sets the shown value back through `set`.
    Restore (*save)() = nullptr;
    /// A Number row's action; `set` and `get` are unused then.
    const NumberAction* number = nullptr;
    /// A choice whose callback acts on the picked option's text (a code the XML lists,
    /// such as a currency), in place of `set` and `get`: called with the option, and
    /// asked for the one in effect (matched against the row's options; none matching
    /// reads as -1).
    void (*set_option)(const std::string& option) = nullptr;
    std::string (*get_option)() = nullptr;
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
        /// The active printer's id: a revert belongs to the printer it was made on.
        std::function<std::string()> printer_id;
    };

    explicit SettingsEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return !revert_.empty();
    }
    /// Drops the pending revert: the server stopped, or every paired browser was forgotten.
    void forget_revert();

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
        Restore restore;     ///< From SettingAction::save; empty sets `value` back
        double number = 0.0; ///< A Number row's value
        std::string option;  ///< The option text of a `set_option` row's value
    };
    /// The values now of @p changes' keys, each once.
    nlohmann::json values_now(const std::vector<Change>& changes) const;

    Env env_;
    /// Values the last POST replaced, in the order it set them, and the printer then active.
    std::vector<Change> revert_;
    std::string revert_printer_;
    /// For each row whose options are a bound list, the list the last GET served: a
    /// POST index means an entry of that list.
    std::map<std::string, std::vector<std::string>> served_lists_;
};

/// The endpoint's Env in the app: files from the asset root, lv_tr, the XML
/// engine's expression evaluator and global subjects. UI thread.
SettingsEndpoint::Env app_settings_env();

} // namespace helix::web_setup
