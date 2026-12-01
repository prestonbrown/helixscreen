// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: the endpoint builds and returns json by value

/// Web Setup's settings API (docs/devel/plans/2026-11-30-web-setup-design.md,
/// "Phase 2: every int/bool setting, generically").
namespace helix::web_setup {

enum class SettingKind { Toggle, Range, Choice };

/**
 * @brief One setting the browser may read and change.
 *
 * What the screen shows for it (label, description, a slider's bounds, a
 * dropdown's options) is read from the settings page's own XML row at run time,
 * so the browser shows the touchscreen's words and nothing here can drift from
 * them. The value goes through the same public setter that row's callback calls.
 */
struct WebSetting {
    /// The setting's json path (relative to the printer's node for a per-printer
    /// setting): the wire id.
    const char* key;
    /// "screen", "printer" or "helixscreen": the Settings hub group.
    const char* group;
    /// The settings page's component (`ui_xml/<page>.xml`); its title is the section.
    const char* page;
    /// The component holding the row: the page itself, or a row component it includes.
    const char* row_file;
    /// The row's `name=` in row_file.
    const char* row;
    SettingKind kind;
    /// Range only: the unit shown after the value ("" when none).
    const char* unit;
    /// Choice only: the stored value of option @p index; null means the index itself.
    int (*option_value)(int index);
    /// Choice only: the options as C++ builds them for the device dropdown
    /// ('\n'-separated); null means the row's `options` attribute.
    const char* (*options)();
    int (*get)();
    void (*set)(int value);
};

/// A setting a manager persists that the browser may not change, and why.
struct ExcludedSetting {
    const char* key;
    const char* reason;
};

/// Every web-editable setting, in page order.
const std::vector<WebSetting>& web_settings();
/// Every manager-table setting kept off the browser, each with its reason.
const std::vector<ExcludedSetting>& excluded_settings();

/// The attributes of the element named @p name in XML text @p xml, entities
/// decoded; nullopt when no element carries that name.
std::optional<std::map<std::string, std::string>> xml_named_attributes(const std::string& xml,
                                                                       const std::string& name);
/// The `title` of the first element carrying one at or after the element named
/// @p name ("" when none): a settings group's header inside its setting_group.
std::string xml_title_after(const std::string& xml, const std::string& name);

/// The largest number of values one POST may carry.
inline constexpr size_t kMaxSettingValues = 64;

/**
 * @brief The settings routes, run on the UI thread (same handoff as the layout routes).
 *
 * All or nothing: every value of a POST is checked against its row before any
 * setter runs. One-deep revert of the values the last POST replaced.
 */
class SettingsEndpoint {
  public:
    struct Env {
        /// The settings rows (web_settings() in the app).
        const std::vector<WebSetting>* rows = nullptr;
        /// The text of `ui_xml/<stem>.xml`, or nullopt when it cannot be read.
        std::function<std::optional<std::string>(const std::string& stem)> read_xml;
        /// The screen's language for an English string (lv_tr in the app).
        std::function<std::string(const std::string&)> translate;
    };

    explicit SettingsEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return !revert_.empty();
    }

  private:
    /// What the screen shows for one row, read from its XML.
    struct Shown {
        std::string label;
        std::string description;
        int min = 0, max = 0, step = 1;
        std::vector<std::pair<int, std::string>> options; ///< value, English label
    };
    std::optional<Shown> shown(const WebSetting& row);
    const WebSetting* find(const std::string& key) const;
    SetupReply get_settings();
    SetupReply apply(const std::string& body);
    SetupReply revert();
    /// Set @p values in order, each through its row's setter; answer them read back.
    SetupReply set_values(const std::vector<std::pair<const WebSetting*, int>>& values);

    Env env_;
    /// Values the last POST replaced, in the order it set them.
    std::vector<std::pair<const WebSetting*, int>> revert_;
};

} // namespace helix::web_setup
