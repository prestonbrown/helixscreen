// include/cfs_status_parse.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "chute_jog_guard.h"
#include "json_fwd.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/**
 * @file cfs_status_parse.h
 * @brief A stock CFS `box` frame and the small status objects around it, read
 *        into plain structs.
 *
 * Moonraker sends deltas, so every parsed sibling-object field is a
 * std::optional and an omitted or null one reads as nullopt. No AmsState. One
 * exception to purity: parse_stock_box resolves material codes through
 * FilamentCatalog::load_codes_cached, which reads the catalog file once behind its
 * own cache mutex, and it logs at debug level.
 */
namespace helix::printer {

/// Static CFS utility functions (code stripping, color parsing, TNN
/// addressing). Material codes resolve through FilamentCatalog::load_codes("cfs").
class CfsMaterialDb {
  public:
    /// Strip the firmware material_type brand-prefix digit (6-char code =
    /// prefix + 5-char catalog id): "101001" -> "01001" (K2, Creality prefix),
    /// "000003" -> "00003" (K1, Generic prefix), sentinels -> ""
    static std::string strip_code(const std::string& code);

    /// Parse CFS color: "0RRGGBB" -> 0xRRGGBB, sentinels -> 0x808080
    static uint32_t parse_color(const std::string& color_str);

    /// Global slot index -> TNN name: 0 -> "T1A", 4 -> "T2A"
    static std::string slot_to_tnn(int global_index);

    /// TNN name -> global slot index: "T1A" -> 0, "T2A" -> 4, invalid -> -1
    static int tnn_to_slot(const std::string& tnn);

    /// Default color for unknown/sentinel slots
    static constexpr uint32_t kDefaultColor = 0x808080;
};

} // namespace helix::printer

namespace helix::cfs {

/// Bays per CFS box. Both firmwares number a bay (box address - 1) * 4 + local.
constexpr int kBaysPerBox = 4;

/// What kind of `box` frame this is. Full frames carry `filament`/`map`/
/// `auto_refill`/`state` or a per-unit `T1`..`T4`; anything else (a bare
/// measuring_wheel tick) changes no state.
struct BoxFrameShape {
    bool has_top_level = false; ///< `filament`, `map`, `auto_refill` or `state`
    bool has_unit_data = false; ///< `T1`..`T4`
};

struct FilamentSensorDelta {
    /// Null until the sensor takes its first reading: no reading, not "no
    /// filament".
    std::optional<bool> filament_detected;
};

struct ExtruderTempDelta {
    std::optional<double> target_c;
    std::optional<double> temperature_c;
};

struct MotorControlDelta {
    std::optional<bool> motor_ready;
};

[[nodiscard]] BoxFrameShape classify_box_frame(const nlohmann::json& box);

/// Each returns nullopt when the frame carries no such object, and a delta with
/// every field it did not state left unset when it does.
[[nodiscard]] std::optional<FilamentSensorDelta>
parse_filament_sensor(const nlohmann::json& params);
[[nodiscard]] std::optional<ExtruderTempDelta> parse_extruder(const nlohmann::json& params);
[[nodiscard]] std::optional<MotorControlDelta> parse_motor_control(const nlohmann::json& params);

/// What the flat box module's `operation` object says a command is doing.
enum class BoxOperationKind { Load, Change, Unload, Runout, Resume, Unknown };

/// A step the module names. Steps with any other name are dropped from the
/// list and reported in BoxOperation::unknown_steps.
enum class BoxStepName { Heat, Cut, Unload, Pull, Insert, Load, Purge, Temperature, Return };

struct BoxOperation {
    BoxOperationKind kind = BoxOperationKind::Unknown;
    /// "running"; any other state is a command stopped on the user or failed.
    bool running = true;
    /// The module's steps in order, skipped ones already left out.
    std::vector<BoxStepName> steps;
    /// Position in `steps` of the step marked active, -1 when none is (between
    /// steps, or the active one carries a name this parse does not know).
    int active_index = -1;
    /// Names the parse dropped, in the order met.
    std::vector<std::string> unknown_steps;
    /// What a stopped command needs from the user (the module's recovery
    /// instruction), empty while it runs or when the frame carries none.
    std::string message;
    /// Seconds since the command started, or since it stopped once stopped.
    int elapsed = 0;
    /// The slot the command loads, -1 when it names none (an unload).
    int target = -1;
    /// Per entry of `steps`: the module marked it done.
    std::vector<bool> done;
    /// The target temperature the active step states, if any.
    std::optional<double> active_temperature;
    /// Every listed step is still pending: the command has started and has not
    /// begun a step yet (it homes first, with the heater already on).
    bool nothing_started = false;
};

/// The `operation` value of a flat box frame. nullopt for null (no command
/// running) and for anything that is not an object. The caller tells a frame
/// that carries no `operation` key (nothing changed) from an explicit null.
[[nodiscard]] std::optional<BoxOperation> parse_box_operation(const nlohmann::json& operation);

/// A fatal fault one box holds: which box, and its wording.
struct FatalBoxFault {
    /// The box's bus address, else its position in `boxes[]`.
    int box = -1;
    /// Worded as the module words it on the console: "<title>. <message>".
    std::string text;
    bool operator==(const FatalBoxFault& o) const {
        return box == o.box && text == o.text;
    }
    bool operator!=(const FatalBoxFault& o) const {
        return !(*this == o);
    }
};

/// The first fatal fault a flat box lists in `boxes[i].fault`. nullopt when no
/// box holds one. An advisory fault (a box off the load path, a noisy cable)
/// and a runout are not fatal, and the module keeps the top-level `fault` of
/// no box.
[[nodiscard]] std::optional<FatalBoxFault> parse_fatal_box_fault(const nlohmann::json& box_state);

/// Whether printer.cfg's saved RS-485 address table names a unit. The K2 keeps
/// it in the SAVE_CONFIG block as `[auto_addr] mb_addr_table_uniids`, one entry
/// per address (`[0]` for an empty one, the unit's uuid otherwise), and it is
/// readable from configfile.settings before the bus discovery that confirms
/// it. Accepts the table parsed or as its config string; false when the
/// section or option is absent or unreadable.
[[nodiscard]] bool has_registered_unit(const nlohmann::json& configfile_settings);

/// The nozzle wiper box.cfg places behind the purge chute: `[box]`
/// clean_left_pos_x/y and clean_right_pos_x/y, read from configfile.settings;
/// the line is the nearer of the two Y values to the bed.
/// Accepts numbers or numeric strings; nullopt when any is absent or unreadable.
[[nodiscard]] std::optional<ChuteWiperLine>
parse_chute_wiper(const nlohmann::json& configfile_settings);

/// True when a per-slot `vender` string carries no occupancy signal. The box
/// reports one of these for an empty bay; `"none"` (lowercase) is also the
/// synthetic default when the array is short. A REAL vendor name or the
/// present-but-unresolved `"unknown"` marker are NOT sentinels: both mean a
/// spool is seated.
[[nodiscard]] bool is_vender_sentinel(const std::string& v);

/// True when a raw per-slot `material_type` string carries no RFID payload.
/// Adds `"unknown"` to the vender sentinel set: for `material_type` it means
/// the reader has nothing for this bay, whereas for `vender` it means a tag IS
/// seated but its vendor did not resolve (prestonbrown/helixscreen#1077).
///
/// Deliberately NOT applied to `color_value`: that field is user-writable
/// (BOX_MODIFY_TN_DATA PART=color_value, from our identity push or the stock
/// LCD) and reads a real color on untagged bays, so it cannot tell a tagged bay
/// from an untagged one. `material_type` is user-writable too, but only ever
/// with a code the firmware itself reported, so a non-sentinel value means a
/// tag was read or the user labeled the bay.
[[nodiscard]] bool is_material_code_sentinel(const std::string& v);

/// The brand a stock bay's `vender` entry names, for a bay whose material
/// code the catalog does not resolve. A tagged bay's entry is the tag's
/// whole 40-character record, which names its supplier rather than being
/// a brand: Creality's code reads as Creality and any other as no brand.
/// `"unknown"` (a seated spool the reader did not resolve) reads as
/// Creality, a sentinel or a third-party tag's raw UID as no brand, and
/// anything else is the box's own vendor name.
[[nodiscard]] std::string brand_from_vender(const std::string& vender);

/// True when @p v is a bare tag UID rather than a name: a third-party tag the
/// reader could not decode (an Anycubic spool, say) reports its 4, 7 or
/// 10-byte UID as hex or decimal. Requiring a digit keeps an all-letter brand
/// like "ACE" a name. A 40-character tag record also matches; callers that
/// read records check for one first.
[[nodiscard]] bool is_raw_tag_uid(const std::string& v);

/// The Spoolman spool a stock bay's `vender` tag record names, or nullopt.
/// Tag writers such as CFTag put the id in the record's serial field
/// (chars 29-34) as six zero-padded decimal digits. Creality writes its
/// factory serial 000001 there, so 1 names no spool, and neither does 0,
/// a serial that is not all digits, or anything but a whole record.
[[nodiscard]] std::optional<int> tag_record_spoolman_id(std::string_view vender);

/// One bay's `vender` entry in a stock frame. `unit` is the T<n> number and
/// `bay` its 0-based position in the unit.
struct BayVender {
    int unit = 0;
    int bay = 0;
    std::string vender;
};

/// Every string `vender` entry a stock `box` frame carries, in unit then bay
/// order. A unit or field the frame omits contributes nothing.
[[nodiscard]] std::vector<BayVender> parse_bay_venders(const nlohmann::json& box);

/// Order @p info's units by address and stand an absent unit in for every
/// address below the highest one that reported nothing, so a bay's global
/// index stays its firmware slot number whichever boxes are on the bus, and
/// state keyed by it stays on that bay. total_slots becomes the index span.
void reserve_address_gaps(AmsSystemInfo& info);

/// No tool routes through an absent unit's bay: the box is not there to feed it.
void unmap_absent_bays(AmsSystemInfo& info);

/// A stock (`T1`..`T4`) `box` object as the whole system it describes: units,
/// bays, tool map, auto-refill groups and the seated lane.
///
/// `own_labels` maps global slot index -> the material_type code THIS app
/// wrote to that bay. Firmware echoes it back forever, so without it a user's
/// own label reads as RFID tag payload and suppresses the untagged presence
/// fallback. nullptr discounts nothing.
[[nodiscard]] AmsSystemInfo
parse_stock_box(const nlohmann::json& box,
                const std::unordered_map<int, std::string>* own_labels = nullptr);

/// Whether configfile's `[box]` section declares a purge chute position
/// (`has_extrude_pos`, 1 on a box.cfg with a calibrated chute). False when the
/// section or option is absent or reads 0.
[[nodiscard]] bool has_chute_extrude_pos(const nlohmann::json& configfile_settings);

/// Whether configfile's `[box]` section holds a cutter position (`cut_pos_x`,
/// which CALIBRATE_CUT_POS writes to box.cfg). nullopt when there is no `[box]`
/// section to ask.
[[nodiscard]] std::optional<bool> has_cut_position(const nlohmann::json& configfile_settings);

} // namespace helix::cfs
