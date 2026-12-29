// include/afc_status_parse.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_tag_reading.h"
#include "ams_types.h"
#include "json_fwd.h"
#include "lane_translation.h"

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/**
 * @file afc_status_parse.h
 * @brief AFC's Moonraker status objects and lane_data records, read into plain
 *        structs.
 *
 * Moonraker sends deltas, so a field a frame may omit is a std::optional and an
 * omitted one reads as nullopt. Several AFC keys also go JSON null on purpose
 * (an eject, a buffer with nothing loaded); those are Clearable, which keeps
 * "said nothing" apart from "said it is gone". A parse decides nothing about
 * slots, tools or actions; AmsBackendAfc applies the result under its lock.
 * Pure: no I/O, no locks, no logging, no AmsState.
 */
namespace helix {

/**
 * @brief Per-extruder info for toolchanger configurations
 *
 * When AFC detects a toolchanger (num_extruders > 1), the webhook status
 * includes per-extruder data: which lane is loaded and which lanes can
 * feed each extruder.
 */
struct AfcExtruderInfo {
    std::string name;                         ///< Extruder name ("extruder", "extruder1")
    std::string lane_loaded;                  ///< Currently loaded lane (or empty)
    std::vector<std::string> available_lanes; ///< Lanes that can feed this extruder
};

namespace afc {

/// Highest tool number a lane may claim. Anything above this is treated as
/// garbage rather than grown into, so a malformed field cannot size a vector.
constexpr int kMaxToolNumber = 64;

/// A key AFC publishes as a value or as JSON null. The outer nullopt is silence
/// (absent, or a value of another type); an engaged empty inner is AFC stating
/// the value is gone.
template <typename T> using Clearable = std::optional<std::optional<T>>;

/// Which AFC surface a lane record came from. The two spell some keys
/// differently on purpose; see read_lane_identity().
enum class LaneSurface {
    Status,   ///< AFC_stepper / AFC_lane get_status()
    LaneData, ///< the Moonraker `lane_data` database namespace
};

/// The spool identity fields both lane surfaces carry, read one way for both.
struct LaneIdentity {
    /// `color`, when it is a string: a colour, a clear ('' or '#'), or junk.
    std::optional<ams::ColorReading> color;
    std::optional<std::string> material;   ///< Empty is a deliberate clear (or a status null)
    std::optional<std::string> spool_name; ///< Empty is a deliberate clear
    /// `spool_id`: an integer link, or null (AFC unlinks on eject).
    Clearable<int> spool_id;
    /// The spool vendor (`vendor_name` or `spool_vendor`). Empty is AFC
    /// stating the lane has no vendor.
    std::optional<std::string> brand;
};

[[nodiscard]] LaneIdentity read_lane_identity(const nlohmann::json& lane, LaneSurface surface);

/// One AFC_stepper / AFC_lane status object.
struct LaneStatusDelta {
    LaneIdentity identity;

    std::optional<bool> prep;
    std::optional<bool> load;
    std::optional<bool> loaded_to_hub;
    /// Published only by units with a selector sensor (HTLF, QuattroBox).
    std::optional<bool> selector;
    std::optional<std::string> buffer_status;
    std::optional<std::string> filament_status;
    std::optional<std::string> filament_status_led;
    std::optional<std::string> endstops;
    std::optional<float> dist_hub;

    std::optional<ams::ColorReading> td1_color;
    /// `td1_td`: the reading, or -1 when the key carries no number.
    std::optional<float> td1_td;
    std::optional<std::string> td1_scan_time;

    /// `multi_color_hexes` as '#'-prefixed, comma-joined hex; empty clears.
    std::optional<std::string> multi_color_hexes;
    Clearable<int> bed_temp;      ///< Rounded to whole degrees
    Clearable<int> extruder_temp; ///< One recommended temperature, rounded
    std::optional<float> weight;
    std::optional<float> initial_weight;
    std::optional<bool> remember_spool;

    std::optional<bool> tool_loaded;
    std::optional<std::string> status;
    /// Whether the frame says anything about where the filament is: tool_loaded,
    /// status, or a prep/load key of any type.
    bool presence_reading = false;

    /// `map`, when present: the tools it lists, empty for an unmap.
    std::optional<std::vector<int>> map;
    /// `current_map`, when present: zero or one tool.
    std::optional<std::vector<int>> current_map;
    /// `lane`: the lane's 1-based position in its unit (`unit: <name>:<n>`),
    /// which is the ACE slot an ACE lane draws from.
    std::optional<int> unit_position;
    std::optional<std::string> hub;      ///< "direct", "direct_load" or a hub name
    std::optional<std::string> extruder; ///< AFC_extruder SECTION name
    Clearable<std::string> runout_lane;
};

[[nodiscard]] LaneStatusDelta parse_lane_status(const nlohmann::json& data);

/// A lane's status from what one status frame said, with the lane's latched
/// prep and load sensors.
[[nodiscard]] SlotStatus lane_slot_status(bool tool_loaded, const std::string& status, bool prep,
                                          bool load);

/// AFC's per-lane `map` grammar: `"T<digits>"`, or a list of them. Entries
/// that are not all digits or exceed kMaxToolNumber are skipped one by one.
[[nodiscard]] std::vector<int> parse_lane_map(const nlohmann::json& map_value);

/// The tool a lane_data key names (`"T<digits>"` within kMaxToolNumber), or -1.
[[nodiscard]] int lane_data_tool_key(const std::string& key);

/// One object-valued record of a lane_data payload.
struct LaneDataRecord {
    std::string key;
    int tool = -1; ///< lane_data_tool_key(key)
    LaneIdentity identity;
    /// The presence the record states, or nullopt when it carries no status
    /// key (AFC's own records carry none).
    std::optional<SlotStatus> status;
};

/// Every object-valued record but the bypass spool's, in the payload's key order.
[[nodiscard]] std::vector<LaneDataRecord> parse_lane_data(const nlohmann::json& lane_data);

/// The payload of a server.database.get_item JSON-RPC reply, at result.value;
/// null when the envelope does not hold one.
[[nodiscard]] const nlohmann::json& database_item_value(const nlohmann::json& response);

/// The AFC object's `message`.
struct Message {
    std::string text; ///< Empty when AFC's queue is empty
    std::string type; ///< "error", "warning" or empty
};

/// A flat-string `units` entry, "<type> <name>".
struct UnitRef {
    std::string type;
    std::string name;
    std::string klipper_key; ///< Status key of the unit-level object
};

/// One `units` entry of the object form, kept by position.
struct UnitEntry {
    std::optional<std::string> name;
    std::optional<bool> connected;
};

struct UnitsDelta {
    std::vector<UnitRef> refs;
    /// Unit name -> lanes, from object entries naming both.
    std::unordered_map<std::string, std::vector<std::string>> lane_map;
    /// One per array element; nullopt where the element is not an object.
    std::vector<std::optional<UnitEntry>> entries;
};

/// The Klipper status key AFC publishes a unit type's object under.
[[nodiscard]] std::string unit_klipper_key(const std::string& type, const std::string& name);

/**
 * Whether @p object_name is a lane published under its unit type's own lane class,
 * `AFC_<type>_lane <name>` (`AFC_canvas_lane CANVAS_1`). Such a lane also registers
 * itself as `AFC_lane <name>` and `AFC_stepper <name>` for frontends, so the alias
 * objects carry its status and this name is neither a unit nor a second lane.
 */
[[nodiscard]] bool is_unit_lane_class_object(std::string_view object_name);

/**
 * The AFC objects worth subscribing to, from @p afc_objects: each lane once. A unit
 * type's own lane class is dropped, and `AFC_stepper <name>` where `AFC_lane <name>`
 * names the same lane object.
 */
[[nodiscard]] std::vector<std::string>
distinct_status_objects(const std::vector<std::string>& afc_objects);

/// The `AFC` object.
struct StateDelta {
    std::optional<std::string> version; ///< Non-empty
    /// current_lane, else current_load; empty when neither names a lane.
    std::string loaded_lane;
    bool mentions_lane = false; ///< current_lane present, any type
    bool mentions_load = false; ///< current_load present, any type
    std::optional<std::string> current_load;
    std::optional<std::string> current_state;
    /// 0-based index of the change in progress, -1 before the first.
    std::optional<int> toolchange_index;
    std::optional<int> number_of_toolchanges;
    std::optional<Message> message;
    std::optional<std::vector<LaneDataRecord>> lanes;
    std::optional<UnitsDelta> units;
    bool no_lanes = false; ///< `lanes` present and an empty list
    std::optional<std::vector<std::string>> hubs;
    std::optional<std::vector<std::string>> buffers;
    std::optional<std::vector<std::string>> extruders;
    Clearable<std::string> next_lane;
    std::optional<bool> position_saved;
    std::optional<std::string> spoolman;
    /// `spoolman` present: true for a URL, false for anything else.
    std::optional<bool> spoolman_configured;
    std::optional<std::vector<std::string>> maps;
    std::optional<bool> multiple_tool_mapping; ///< AFC's enable_multiple_mapping opt-in
    std::optional<bool> quiet_mode;
    std::optional<bool> led_state;
    std::optional<int> num_extruders;
    /// system.extruders, sorted by name.
    std::optional<std::vector<AfcExtruderInfo>> system_extruders;
    std::optional<bool> error_state;
    std::optional<bool> bypass_state;
};

[[nodiscard]] StateDelta parse_state(const nlohmann::json& afc_data);

/// One AFC_hub object.
struct HubDelta {
    std::optional<bool> state;
    std::optional<float> bowden_length;
    std::optional<bool> cut; ///< the hub's cutter is enabled
};

[[nodiscard]] HubDelta parse_hub(const nlohmann::json& data);

/// One AFC_buffer object.
struct BufferDelta {
    std::optional<std::vector<std::string>> lanes;
    std::optional<bool> fault_detection_enabled;
    std::optional<float> distance_to_fault;
    std::optional<float> error_sensitivity;
    std::optional<std::string> state;
    Clearable<std::string> active_lane;
    Clearable<float> rotation_distance;
    Clearable<float> fault_timer;
    std::optional<float> multiplier;
    std::optional<float> multiplier_high;
    std::optional<float> multiplier_low;
    std::optional<float> fps_value;
    std::optional<float> smoothed_fps;
    std::optional<float> set_point;
};

[[nodiscard]] BufferDelta parse_buffer(const nlohmann::json& data);

/// AFC_buffer's `state` word as the buffer's shape. AFC names what its motor does
/// about the shape: "Trailing" slows the feed of a compressed buffer, "Advancing"
/// speeds the feed of an expanded one.
[[nodiscard]] BufferMotion buffer_motion(const std::string& state);

/// Overlays the fields @p delta carries onto @p health; an omitted field keeps
/// its value and a cleared one returns to the not-reported sentinel.
void apply_buffer_delta(BufferHealth& health, const BufferDelta& delta);

/// One AFC_extruder object.
struct ExtruderObjectDelta {
    std::optional<bool> tool_start;
    /// AFC_extruder.tool_start / tool_end: the sensors' pin options, null where unset.
    Clearable<std::string> tool_start_pin;
    Clearable<std::string> tool_end_pin;
    std::optional<bool> tool_end;
    std::optional<bool> on_shuttle;
    Clearable<std::string> lane_loaded;
    std::optional<std::string> status;
    std::optional<bool> next_pickup;
    std::optional<bool> is_standalone;
    std::optional<float> tool_stn;                   ///< Sensor-to-nozzle distance (mm)
    std::optional<float> tool_stn_unload;            ///< Unload retraction distance (mm)
    std::optional<float> tool_sensor_after_extruder; ///< Post-sensor clear distance (mm)
};

[[nodiscard]] ExtruderObjectDelta parse_extruder_object(const nlohmann::json& data);

/// Whether an AFC_extruder pin option names a sensor at the toolhead, as the
/// configfile's pin_tool_start / pin_tool_end and the status's tool_start /
/// tool_end both spell it. "buffer" borrows the buffer's switch and registers
/// none; empty, "none" and "unknown" name none.
[[nodiscard]] bool toolhead_sensor_pin_fitted(std::string_view pin);

/// The live hardware state an ACE Pro unit run through AFC publishes on its
/// `AFC_ACE <name>` / `AFC_ACE2 <name>` object (AFC DEV, AFC_ACE.py get_status).
/// A null value states nothing, the same as an absent key.
struct AceUnitDelta {
    /// `ace_dryer`: the dryer's status word ("drying", "heater_err", or one of
    /// AFC's idle words such as "stop"). Its key is what says the unit has a
    /// dryer AFC drives.
    std::optional<std::string> dryer_status;
    std::optional<float> dryer_target_c;    ///< `ace_dryer_target`
    std::optional<int> dryer_remaining_min; ///< `ace_dryer_remain`
    std::optional<int> dryer_duration_min;  ///< `ace_dryer_duration`
    /// `ace_dry_rotate`: the cycle turns the spools (AFC_ACE_DRY ROTATE=1). Its
    /// key says the AFC in use can rotate an ACE's spools at all.
    std::optional<bool> dry_rotate;
    std::optional<float> temperature_c; ///< `ace_temp`, the box's ambient reading
    std::optional<float> humidity_pct;  ///< `ace_humidity` (ACE 2 only)
    /// `ace_slots`, by ACE slot (0-based): each slot's tag, nullopt where the
    /// ACE has no tag read for it (no tag, a read in progress, no spool).
    std::optional<std::vector<std::optional<ams::TagReading>>> slot_tags;
    /// `ace_status`: "busy" while the ACE moves filament, "ready" at rest.
    std::optional<std::string> status;
    /// `ace_action`: what the ACE is doing, "feeding(slot 0)" or "" at rest.
    std::optional<std::string> action;
};

/// What an ACE's `ace_action` says it is doing: a verb ("feeding", "rollback",
/// "preloading", "unwinding") and the ACE slot it works, -1 where it names none.
struct AceAction {
    std::string verb;
    int slot = -1;
};

/// Read an `ace_action` value (AFC_ACE.py `_derive_action`: "verb(slot N)", a bare verb, or ""
/// at rest). Empty for "" and for a value with no verb.
[[nodiscard]] std::optional<AceAction> parse_ace_action(std::string_view action);

/// What an AFC lane's own drive is doing (helix::lane_motion_for() turns it into motion): its
/// @p lane_status `Ejecting` retracts and `HUB Loading` feeds; a busy ACE working the lane's ACE
/// slot @p ace_slot feeds (feeding, preloading) or retracts (rollback, unwinding); and a lane
/// motor @p prep_staging a spool just inserted (its prep sensor up, its load sensor not yet) feeds.
[[nodiscard]] LaneDrive lane_drive(std::string_view lane_status, bool prep_staging,
                                   const std::optional<AceAction>& ace_action, int ace_slot);

/// Whether an action prompt titled @p title is one AFC raised.
///
/// AFC's prompts are plain `// action:prompt_begin <title>` lines (AFC_respond.py),
/// with nothing marking where they came from, so the title is the only signal.
/// Matches every title AFC v1.2.0 and DEV build: the ones naming AFC, the
/// calibration and TD-1 flows (their titles name the unit, a lane or a
/// `tool_stn` step), and the fixed toolhead-load titles.
[[nodiscard]] bool is_afc_prompt_title(const std::string& title);

/// Whether an ACE dryer status word means a cycle is running. The idle words
/// are AFC_ACE.py's `_DRYER_IDLE`.
[[nodiscard]] bool ace_dryer_running(const std::string& status);

/// The dryer and climate a Bambu AMS run through AFC publishes on its
/// `AFC_BambuAMS <name>` object (AFC_BambuAMS.py get_status). The cycle's
/// numbers go null when no cycle runs, which clears them.
struct BambuUnitDelta {
    /// `has_heater`: false on a unit that cannot dry (AMS, AMS lite). Its key is
    /// what says the unit is one.
    std::optional<bool> has_heater;
    std::optional<float> dry_max_temp_c; ///< `dry_max_temp`: the hottest it dries at
    std::optional<bool> drying;          ///< `drying`
    Clearable<float> dry_target_c;       ///< `dry_target`
    Clearable<int> dry_remaining_min;    ///< `dry_remaining`, published in seconds
    Clearable<int> dry_duration_min;     ///< `dry_minutes`
    Clearable<int> dry_rotate;           ///< `dry_rotate`: 1 while the cycle turns the spools
    Clearable<float> temperature_c;      ///< `temperature`; null while the box reports none
    Clearable<float> humidity_pct;       ///< `humidity`; null while the box reports none
    /// `ams_model`, the hardware: ams1, ams2 (AMS 2 Pro), ht, lite, or boxed
    /// (an AMS whose generation is unknown).
    std::optional<std::string> model;
    /// `fw_version` and `fw_model`, the unit's answer to the version query; null until it answers.
    Clearable<std::string> fw_version;
    Clearable<std::string> fw_model;
};

/// Whether a unit's firmware is a BMCU's. A BMCU answers as an AMS and AFC lists it as one, but
/// its version is 10 or later or all zeros, which no AMS firmware is (AFC's is_bmcu()).
[[nodiscard]] bool is_bmcu_firmware(const std::string& version, const std::string& model);

/// One unit-level object (AFC_BoxTurtle, AFC_OpenAMS, AFC_vivid, AFC_ACE, ...).
struct UnitObjectDelta {
    std::optional<std::vector<std::string>> lanes;
    std::optional<std::vector<std::string>> extruders;
    std::optional<std::vector<std::string>> hubs;
    std::optional<std::vector<std::string>> buffers;
    /// Set when the object carries any `ace_` hardware field.
    std::optional<AceUnitDelta> ace;
    /// Set when the object carries any of a Bambu AMS's dryer or climate fields.
    std::optional<BambuUnitDelta> bambu;
    /// A CFS unit's `cfs.lanes.<lane>.tag`, by lane name: the decoded tag, or
    /// nullopt for a lane whose last read found none (AFC_CFS.py, AFC DEV).
    std::optional<std::map<std::string, std::optional<ams::TagReading>>> cfs_lane_tags;
};

[[nodiscard]] UnitObjectDelta parse_unit_object(const nlohmann::json& data);

/// Every field parse_unit_object() reads: the subscription for a unit object.
/// Moonraker delivers only subscribed fields after the first snapshot.
[[nodiscard]] std::vector<std::string> unit_object_fields();

/// How fast AFC moves a lane's filament on a long move, from the config Klipper read.
struct LongMoveSpeed {
    std::string lane; ///< lowercased
    float forward_mm_s = 0.0f;
    float reverse_factor = 1.0f; ///< Times the forward speed
};

/// SET_LONG_MOVE_SPEED's limits: FWD_SPEED in mm/s, RWD_FACTOR a multiplier AFC raises to
/// 0.5 when it is lower.
constexpr float kLongMoveMinMmS = 50.0f;
constexpr float kLongMoveMaxMmS = 500.0f;
constexpr float kReverseFactorMin = 0.5f;
constexpr float kReverseFactorMax = 1.2f;

/// Each lane's long move speed, from configfile.settings: the lane's own option, else its
/// unit's, else [AFC]'s. A lane none of them states is left out.
[[nodiscard]] std::vector<LongMoveSpeed> parse_long_move_speeds(const nlohmann::json& settings);

struct UnitTopology {
    PathTopology topology = PathTopology::HUB;
    std::vector<bool> lane_is_hub_routed; ///< Parallel to the unit's lanes
};

/// A unit's topology from its lanes' hub routing, decided by
/// helix::printer::afc_unit_topology(); a lane with no routing yet counts as
/// neither direct nor hub-routed. `printer_extruder_count` is AFC's
/// `system.num_extruders`, 0 while unknown.
[[nodiscard]] UnitTopology
derive_unit_topology(const std::vector<std::string>& lanes, size_t extruder_count, size_t hub_count,
                     size_t printer_extruder_count,
                     const std::unordered_map<std::string, std::string>& lane_hub_routing);

/// One OpenAMS humidity chip reading.
struct OamsEnvironmentReading {
    std::string unit; ///< The chip's object name, lowercased, without its prefix
    std::optional<float> temperature_c;
    std::optional<float> humidity_pct;
};

/// Every OpenAMS humidity chip object in a status frame.
[[nodiscard]] std::vector<OamsEnvironmentReading>
parse_oams_environment(const nlohmann::json& params);

/// A filament switch (`AFC_BridgeBox_switch <name>`): one box that routes the
/// lanes of the units on its inlets to either of two extruders, its outlets.
struct SwitchDelta {
    std::optional<bool> answering;  ///< `answering`: the switch reports its state
    std::optional<bool> calibrated; ///< `calibrated`
    /// `outlets`: the AFC extruder each outlet feeds, by outlet letter; an outlet
    /// that feeds none is left out.
    std::optional<std::map<std::string, std::string>> outlets;
    /// `lanes`: the AFC extruder each lane through the switch loads into now,
    /// by lane name.
    std::optional<std::map<std::string, std::string>> lanes;
};

[[nodiscard]] SwitchDelta parse_switch(const nlohmann::json& data);

/// `AFC_RFID_scan`'s `lanes`: every lane with a tag reader, by lane name, true
/// where AFC_RFID_SCAN can read it now. nullopt where the object says nothing.
[[nodiscard]] std::optional<std::map<std::string, bool>>
parse_rfid_scan_lanes(const nlohmann::json& data);

/// The `toolchanger` object, as the AFC backend reads it.
struct ToolchangerDelta {
    std::optional<int> tool_number; ///< Only an integer counts
    std::string status;             ///< Empty when absent or not a string
};

/// Every object a status frame carries that the AFC backend reads, keyed by
/// object name. The frame does not know which lanes, hubs or units the backend
/// has; it parses every object of each kind and the backend picks the ones it
/// knows.
struct StatusFrame {
    std::optional<StateDelta> afc;        ///< `AFC`
    std::optional<StateDelta> afc_legacy; ///< `afc`, published by older AFC versions
    /// The first object-valued `AFC_stepper ` or `AFC_lane ` key, in frame order.
    std::optional<std::string> first_lane_key;
    std::map<std::string, LaneStatusDelta> stepper_lanes;       ///< `AFC_stepper <lane>`
    std::map<std::string, LaneStatusDelta> lane_lanes;          ///< `AFC_lane <lane>` (OpenAMS)
    std::map<std::string, HubDelta> hubs;                       ///< `AFC_hub <hub>`
    std::map<std::string, ExtruderObjectDelta> extruders;       ///< `AFC_extruder <extruder>`
    std::map<std::string, BufferDelta> buffers;                 ///< `AFC_buffer <buffer>`
    std::map<std::string, SwitchDelta> switches;                ///< `AFC_BridgeBox_switch <name>`
    std::optional<std::map<std::string, bool>> rfid_scan_lanes; ///< `AFC_RFID_scan` lanes
    /// Any other `AFC_<type> <name>` object, keyed by the whole status key
    /// (unit_klipper_key()).
    std::map<std::string, UnitObjectDelta> units;
    std::vector<OamsEnvironmentReading> environment;
    std::optional<ToolchangerDelta> toolchanger;
};

[[nodiscard]] StatusFrame parse_status_frame(const nlohmann::json& params);

} // namespace afc
} // namespace helix
