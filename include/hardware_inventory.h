// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file hardware_inventory.h
 * @brief The per-printer record of every discovered object and the state the user gave it
 *
 * One map per printer, `<printer>/hardware/inventory`: Klipper object name (or a filament
 * system's expected-hardware name) to a stored state. "In use" is never stored: it is
 * read from the roles and settings each time, so re-pointing a role moves it at once.
 *
 * classify() is the one place that turns the stored map, what discovery found and what
 * is in use into the rows Hardware Health shows and the warnings the validator raises.
 *
 * @threading Main thread (reads Config). discovered_items() and classify() are pure.
 */

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class Config;
class IMoonrakerClient;
class PrinterDiscovery;
} // namespace helix

namespace helix::inventory {

/// What a row is. Objects of any other kind (MCUs, steppers, probes) have no row.
enum class Kind : uint8_t {
    Extruder,
    Heater, ///< heater_bed, heater_generic
    TemperatureSensor,
    Fan,
    Led,
    FilamentSensor,
    FilamentSystem,
};

/// The persisted part. Seen marks an object first recorded while it was in use: it
/// warns only while still in use, so re-pointing its role settles it.
enum class Stored : uint8_t { New, Seen, Acknowledged, Ignored, NotATool };

/// What a row shows.
enum class State : uint8_t { InUse, New, Acknowledged, Ignored, NotATool };

[[nodiscard]] const char* stored_to_string(Stored s);
/// An unknown value reads as New: a row the user has not answered.
[[nodiscard]] Stored stored_from_string(std::string_view s);

/// The row kind of one name, from the hardware object table (or the filament
/// system table). nullopt for every object without a row.
[[nodiscard]] std::optional<Kind> kind_of(std::string_view name);

struct Discovered {
    std::string name;
    Kind kind;
};

/// True for a filament sensor that a filament system's backend owns. Discovery
/// leaves these out, and classify() never reports one missing.
[[nodiscard]] bool is_ams_owned(const std::string& name, Kind kind, const PrinterDiscovery& hw);

/// Every object with a row in this discovery, in discovery order. A filament
/// system's own sensors are left out: its backend owns them.
[[nodiscard]] std::vector<Discovered> discovered_items(const PrinterDiscovery& hw);

/// Names in use on the active printer: every hardware role, the configured LED
/// strips, the saved filament sensors, every detected filament system, and every
/// extruder when the printer numbers its tools itself (not_a_tool_applies() false).
[[nodiscard]] std::vector<std::string> in_use_names(Config* config, const PrinterDiscovery& hw);

/// The configured LED strips, in precedence order: leds/auto_state/strips, then
/// the selection keys an older config may still hold. Empty when none is configured.
[[nodiscard]] std::vector<std::string> configured_led_strips(Config* config);

struct Item {
    std::string name;
    Kind kind;
    State state;
    bool present;
    /// Absent and still owed a warning: in use, Acknowledged or Not a tool.
    [[nodiscard]] bool missing() const {
        return !present &&
               (state == State::InUse || state == State::Acknowledged || state == State::NotATool);
    }
};

/// Whether Hardware Health lists @p item among the issues (not found, or new and
/// present) rather than under All hardware.
[[nodiscard]] bool listed_as_issue(const Item& item);
/// The untranslated words Hardware Health shows for a row's state.
[[nodiscard]] const char* state_label(State state);
/// The kind's stable name, for the wire: "extruder", "heater", ...
[[nodiscard]] const char* kind_name(Kind kind);
/// The state's stable name, for the wire: "in_use", "new", ...
[[nodiscard]] const char* state_name(State state);

/// What a Hardware Health row's buttons do.
enum class RowAction : uint8_t {
    None,
    SetUp,    ///< open the settings page that gives this kind a role
    Ignore,   ///< never warn about it
    Watch,    ///< stop ignoring it
    AskTool,  ///< a new extruder: ask whether it is a tool
    NotATool, ///< mark an extruder Not a tool
    IsATool,  ///< undo Not a tool
};

struct RowActions {
    RowAction primary = RowAction::None;
    RowAction secondary = RowAction::None;
};

/// Whether @p kind has a settings page that gives it a role.
[[nodiscard]] bool has_setup_step(Kind kind);

/// Whether marking an extruder Not a tool means anything here: the tools come from
/// counting extruders, not from tool objects, fixed toolheads or a filament system.
[[nodiscard]] bool not_a_tool_applies(const PrinterDiscovery& hw);

/// The buttons a row offers, from its state: the one decision every row reads.
/// @p not_a_tool_applies offers an extruder the Not a tool question.
[[nodiscard]] RowActions row_actions(const Item& item, bool not_a_tool_applies);

class Inventory {
  public:
    /// The active printer's map. Missing or malformed reads as empty.
    static Inventory load(const Config& config);
    /// Write the map to the active printer. Does not save the file.
    void store(Config& config) const;

    [[nodiscard]] std::optional<Stored> stored(const std::string& name) const;
    void set(const std::string& name, Stored state);
    [[nodiscard]] const std::map<std::string, Stored>& entries() const {
        return entries_;
    }

    /// Extruders marked Not a tool, sorted. Discovery and ToolState leave them out
    /// of the tools.
    [[nodiscard]] std::vector<std::string> non_tool_extruders() const;

    /// Settle this discovery into the map. A present object with no entry is
    /// recorded Seen when in use (a filament system Acknowledged, since it is in
    /// use only while detected) and New otherwise; a Seen object that is present
    /// and no longer in use becomes Acknowledged. Returns the names recorded New.
    std::vector<std::string> record_discovery(const std::vector<Discovered>& present,
                                              const std::vector<std::string>& in_use);

    /// Every present object and every stored one, for display and warnings. A New
    /// entry that is absent has no row; nor has a Seen one no longer in use, nor a
    /// temperature sensor with no role, nor a stored filament sensor that @p hw's
    /// filament system owns.
    [[nodiscard]] std::vector<Item> classify(const std::vector<Discovered>& present,
                                             const std::vector<std::string>& in_use,
                                             const PrinterDiscovery& hw) const;

  private:
    std::map<std::string, Stored> entries_;
};

/// Hand the ACTIVE printer's Not a tool marks to @p client, whose discovery parse
/// reads them on the WebSocket thread. Main thread; call before every
/// discover_printer(), so a printer switch or a cleared inventory never leaves the
/// previous printer's marks in the client.
void push_non_tool_extruders(IMoonrakerClient& client, const Config& config);

/// Hands out each missing name once per process for each printer, so a
/// reconnect in the same boot repeats nothing.
class MissingNoticeGate {
  public:
    static MissingNoticeGate& instance();
    /// The names of @p missing not yet handed out for @p printer_key.
    std::vector<std::string> take(const std::string& printer_key,
                                  const std::vector<std::string>& missing);
    /// Forget every name under @p prefix for @p printer_key that @p missing does not
    /// hold, so it is told again if it goes missing again.
    void keep_only(const std::string& printer_key, const std::string& prefix,
                   const std::vector<std::string>& missing);
    /// A new boot, for tests.
    void reset() {
        warned_.clear();
    }

  private:
    std::set<std::string> warned_;
};

} // namespace helix::inventory
