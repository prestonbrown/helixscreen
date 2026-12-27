// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/// @file ams_backend.h
/// @brief What a filament system can say and do, for UI and AmsState to use without naming one
///
/// Every call that acts runs on the main thread. Implementations lock their own mutex_; where a
/// comment here says not to hold it, the call takes it.

#pragma once

#include "ams_bypass_policy.h"
#include "ams_capability.h"
#include "ams_environment_zone.h"
#include "ams_error.h"
#include "ams_step_operation.h"
#include "ams_tag_reading.h"
#include "ams_types.h"
#include "display_numbering.h"
#include "error_event.h"
#include "filament_slot_override.h"
#include "firmware_routing.h"
#include "lane_binding.h"
#include "lane_source_store.h"
#include "lane_tags.h"
#include "print_start_params.h"
#if HELIX_HAS_TOOL_MAP_EDITOR
#include "tool_map_draft.h"
#endif // HELIX_HAS_TOOL_MAP_EDITOR
#include "tool_mapping_origin.h"
#include "toolchanger_addon.h"
#include "toolhead_style.h"

namespace helix {
class IMoonrakerAPI;
#ifdef HELIX_ENABLE_MOCKS
class AmsBackendMock;
#endif
class AmsState;
class IMoonrakerClient;
class PrinterDiscovery;
} // namespace helix

#include <any>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

/// The answers a backend gives the same way for its whole life: one `static constexpr BackendTraits
/// kTraits` per backend, returned from AmsBackend::traits() and read by the predicate of the same
/// name, which documents the field. An answer that depends on discovery, on configuration that
/// arrives later or on live status is a virtual on AmsBackend instead. AmsBackendMock copies the
/// kTraits of the backend it stands in for.
struct BackendTraits {
    bool load_feeds_filament = false;
    bool load_swaps_seated_lane = false;
    bool tracks_consumption_natively = false;
    bool hub_on_toolhead = false;
    bool has_per_slot_loaded_authority = false;
    bool filament_ops_self_home = false;
    bool filament_ops_mount_head = false;
    bool supports_reset = true;
    bool reset_moves_filament = false;
    bool supports_recover_with_state = false;
    bool supports_lane_preload = false;
    bool supports_force_eject = false;
    bool ejects_loaded_lane = false;
    bool cold_lane_ops_refused_during_print = false;
    bool can_clear_unaccounted_toolhead = false;
    bool supports_gate_select = false;
    bool supports_gate_check = false;
    bool should_suppress_idle_runout_modal = false;
    bool bypass_is_virtual = false;
    bool allows_implicit_chaining = true;
    bool has_physical_tray = true;
    bool slot_status_tracks_filament = true;
    bool should_hide_slot_tool_badge = false;
    bool requires_preprint_send = false;
    bool supports_auto_heat_on_load = false;
    bool supports_auto_heat_on_unload = false;
    bool recovers_filament_on_resume = false;
    bool has_environment_sensors = false;
    bool holds_optimistic_action = false;
    bool unloads_stand_alone = false;
    bool raises_runout_fault = false;
    bool raises_runout_fault_during_job = false;
    /// How long, in seconds, a runout pause waits for this backend's own fault before HelixScreen
    /// shows its runout guidance (helix::runout_ownership). Read only with
    /// raises_runout_fault_during_job.
    uint8_t runout_fault_grace_s = 30;
    bool parks_filament_off_toolhead_when_idle = false;
    bool sets_active_spool_on_link = false;
    bool print_routing_resets_to_identity = false;
    bool remap_swaps_lanes = false;
    bool heads_share_heater = false;
    bool carriage_can_be_empty = false;
    bool heads_are_fixed = false;
    bool firmware_owns_lane_identity = false;
    bool select_slot_moves_toolhead = false;
    bool clears_override_without_slot = false;
    helix::ui::LaneNoun lane_noun = helix::ui::LaneNoun::Slot;
    helix::ui::LaneNoun tool_noun = helix::ui::LaneNoun::Tool;
    helix::ui::ToolNumberStyle tool_number_style = helix::ui::ToolNumberStyle::Physical;
    ToolheadStyle toolhead_style_hint = ToolheadStyle::AUTO;

    // One-byte members with no padding, so the bytes are the value.
    bool operator==(const BackendTraits& o) const {
        static_assert(std::has_unique_object_representations_v<BackendTraits>);
        return std::memcmp(this, &o, sizeof(BackendTraits)) == 0;
    }
    bool operator!=(const BackendTraits& o) const {
        return !(*this == o);
    }
};

/// How a head's filament op is done on this machine.
enum class FilamentOpSupport : uint8_t {
    Automatic,   ///< The backend runs it
    Manual,      ///< The user does it by hand; the reason says how
    Unavailable, ///< It cannot be done here; the reason says why
};

/// What one head can do with filament, and why not. Whether the head is mounted is never an input:
/// a backend that needs the tool on the carriage to feed it mounts it inside the op.
struct HeadFilamentOps {
    FilamentOpSupport load = FilamentOpSupport::Automatic;
    FilamentOpSupport unload = FilamentOpSupport::Automatic;
    std::string load_reason;   ///< Translated; empty when load is Automatic
    std::string unload_reason; ///< Translated; empty when unload is Automatic
    /// A Manual load here is a hand push into the head's own extruder, so the screen offers the
    /// guided manual load (heat, push, prime) in place of the reason.
    bool guided_hand_load = false;
};

/// The entry of @p list that @p material names: case-insensitive exact match, then @p aliases, then
/// the filament database's compat_group ("Wood PLA" -> "PLA"). nullopt without one;
/// AmsBackend::normalize_material() adds a fallback.
[[nodiscard]] std::optional<std::string>
match_material(const std::string& material, const std::vector<std::string>& list,
               const std::vector<std::pair<std::string, std::string>>& aliases = {});

/// One filament system. Everything firmware-specific stays inside the class that implements it; an
/// operation returns once it is sent, and events say what became of it.
class AmsBackend : public AmsCapabilityHost {
  public:
    virtual ~AmsBackend() = default;

    /// Event names, for the callback of set_event_callback().
    static constexpr const char* EVENT_STATE_CHANGED = "STATE_CHANGED"; ///< System state updated
    static constexpr const char* kEventSlotChanged = "SLOT_CHANGED";    ///< Slot info updated
    static constexpr const char* kEventLoadComplete = "LOAD_COMPLETE";  ///< Load operation finished
    static constexpr const char* kEventUnloadComplete =
        "UNLOAD_COMPLETE";                                           ///< Unload operation finished
    static constexpr const char* kEventToolChanged = "TOOL_CHANGED"; ///< Tool change completed
    static constexpr const char* kEventError = "ERROR";              ///< Error occurred
    /// Klipper rejected an Endless Spool switch after it was sent: the switch the user flipped goes
    /// back to what the backend still reports.
    static constexpr const char* kEventEndlessSpoolRefused = "ENDLESS_SPOOL_REFUSED";

    // Lifecycle

    /// Connects and starts to follow the printer's state.
    virtual AmsError start() = 0;

    /// Safe to call when not started.
    virtual void stop() = 0;

    /// Abandon the subscriptions without unsubscribing, at shutdown, when the IMoonrakerClient may
    /// already be gone.
    virtual void release_subscriptions() {}

    /// Last word to the printer before the client disconnects (a printer switch or app exit), so a
    /// backend can end an operation that would leave the printer holding heaters or a machine
    /// state. May block briefly for a reply. Subjects may change; no modal may open and nothing may
    /// navigate.
    virtual void before_disconnect() {}

    /// The user expects a fresh view of the slots (opening the assignment screen): re-read them
    /// from the printer. Called repeatedly, so an override coalesces.
    virtual void request_resync() {}

    [[nodiscard]] virtual bool is_running() const = 0;

    /// This backend's place in AmsState::backends_; -1 until AmsState::add_backend() stamps it.
    [[nodiscard]] int backend_index() const {
        return backend_index_;
    }

    /// The lane id of one of this backend's slots: several backends coexist, so a slot index alone
    /// names a position on each. kInvalidLaneId, which the lane functions drop, for a backend not
    /// registered or an index outside its block. Ask the backend an edit is written through, or the
    /// record lands on another lane.
    [[nodiscard]] helix::ams::LaneId lane_id(int slot_index) const {
        return helix::ams::lane_id_for(backend_index_, slot_index);
    }

  private:
    /// Stamped once, by AmsState::add_backend(): a second writer would file every later record on
    /// another backend's lanes.
    friend class AmsState;
    void set_backend_index(int index) {
        backend_index_ = index;
    }

    int backend_index_ = -1;

  public:
    // Events

    /// @p event_name is one of the names above, @p data a JSON string or empty.
    using EventCallback =
        std::function<void(const std::string& event_name, const std::string& data)>;

    virtual void set_event_callback(EventCallback callback) = 0;

    // State

    /// A copy of the whole state.
    [[nodiscard]] virtual AmsSystemInfo get_system_info() const = 0;

    /// Re-format status text composed from translated parts ("Lane 2: Load failed"). Main thread,
    /// on every language switch, before AmsState reads the backend again. A fixed phrase stored as
    /// its catalog key (TR_NOOP) needs nothing: AmsState translates operation_detail when it shows
    /// it.
    virtual void refresh_translated_texts() {}

    [[nodiscard]] virtual AmsType get_type() const = 0;

    /// The constant answers; see BackendTraits.
    [[nodiscard]] virtual BackendTraits traits() const {
        return {};
    }

    /// The firmware sets Moonraker's active Spoolman spool on a load or unload, so HelixScreen must
    /// not.
    [[nodiscard]] virtual bool manages_active_spool() const {
        return false;
    }

    /// Linking a spool to the loaded lane makes the firmware set the active spool. Asked only with
    /// manages_active_spool(): a backend that switches it on a lane load may never see a link as
    /// one, and the app then sets it for the user's link of the loaded lane.
    [[nodiscard]] bool sets_active_spool_on_link() const {
        return traits().sets_active_spool_on_link;
    }

    /// A Klipper status field that says which slot is feeding now: the object, the path inside it,
    /// and each value (spelled as helix::feed_signal_key() spells it) with the slot it names.
    struct FeedSlotSignal {
        std::string object;
        std::vector<std::string> path;
        std::vector<std::pair<std::string, int>> value_slots;
    };

    /// The status fields that say which slot feeds the toolhead now. The HelixPrint plugin follows
    /// them to switch the active spool where this backend does not (manages_active_spool()). Empty
    /// when there is none, or when the extruder that prints already says it.
    [[nodiscard]] virtual std::vector<FeedSlotSignal> feed_slot_signals() const {
        return {};
    }

    /// Every tool prints through one shared extruder and heater. The heater only heats the mounted
    /// nozzle, so heater surfaces show one temperature that follows the mounted tool.
    [[nodiscard]] bool heads_share_heater() const {
        return traits().heads_share_heater;
    }

    /// Why the nozzle must not be given a target above 0 now (no tool mounted on a shared-heater
    /// changer), or empty.
    [[nodiscard]] virtual std::string nozzle_heat_blocked_reason() const {
        return {};
    }

    /// The toolhead style this backend implies when the printer database has none; AUTO is no
    /// opinion.
    [[nodiscard]] ToolheadStyle toolhead_style_hint() const {
        return traits().toolhead_style_hint;
    }

    [[nodiscard]] virtual SlotInfo get_slot_info(int slot_index) const = 0;

    /// What the tag of the spool now in the slot states, kept while a user edit overrides it, so
    /// the editor can mark the fields that came from the tag and restore them
    /// (helix::ams::reset_to_tag). Thread-safe.
    [[nodiscard]] virtual std::optional<helix::ams::TagReading> tag_reading(int slot_index) const {
        (void)slot_index;
        return std::nullopt;
    }

    /// What a `lane_tags <name>` object or `lane_status.tags` (SPEC.md §2.4) reports for the slot's
    /// lane: whether a tag is on the reader now, and the UID last read. No decoded contents, unlike
    /// tag_reading(). Thread-safe.
    [[nodiscard]] virtual std::optional<helix::lane_tags::LaneTag> lane_tag(int slot_index) const {
        (void)slot_index;
        return std::nullopt;
    }

    /// The firmware keeps the slot's filament record from the spool's tag and refuses edits to it:
    /// the tag states color and translucency, and an edit to either never reaches the firmware.
    /// Thread-safe.
    [[nodiscard]] virtual bool tag_owns_filament_record(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /// Per field, whether get_slot_info() shows the tag's value. Empty without a tag_reading().
    /// Thread-safe.
    [[nodiscard]] helix::ams::TagProvenance tag_provenance(int slot_index) const {
        const std::optional<helix::ams::TagReading> tag = tag_reading(slot_index);
        if (!tag) {
            return {};
        }
        return helix::ams::tag_provenance(*tag, get_slot_info(slot_index));
    }

    [[nodiscard]] virtual AmsAction get_current_action() const = 0;

    /// A tool or lane change is running, whoever started it: the mounted head and its offsets can
    /// be about to change while the last report still names the old ones.
    [[nodiscard]] virtual bool tool_change_running() const {
        return ams_action_is_busy(get_current_action());
    }

    /// -1 for none, -2 for bypass on Happy Hare.
    [[nodiscard]] virtual int get_current_tool() const = 0;

    /// -1 for none, -2 for bypass on Happy Hare.
    [[nodiscard]] virtual int get_current_slot() const = 0;

    /// The slot that feeds @p extruder_idx (0 = extruder, 1 = extruder1), on a changer with one
    /// spool per tool. nullopt: callers use the total filament used and get_current_slot().
    [[nodiscard]] virtual std::optional<int> slot_for_extruder(int extruder_idx) const {
        (void)extruder_idx;
        return std::nullopt;
    }

    /// Where the printer sends each tool of a file nobody remapped. The default answers a standing
    /// table the firmware routes by and has stated (firmware_reported_tool_mapping(): an AFC lane
    /// map, a Happy Hare TTG map), and otherwise tool N on lane N without an upper bound. Override
    /// where the hardware differs: a fixed number of heads (Snapmaker U1), or a table published
    /// another way (AD5X IFS, OpenAMS groups, ACEPRO slot tool numbers). A live map is no default
    /// when it is sent per print.
    ///
    /// @note Never call it with mutex_ held: get_tool_mapping() takes it.
    [[nodiscard]] virtual helix::FirmwareRouting firmware_default_routing() const;

    /// The firmware picks each tool's lane when the print starts, so firmware_default_routing()
    /// names none (FirmwareRouting::picked_at_print()) and no surface claims one.
    [[nodiscard]] virtual bool firmware_picks_lanes_at_print() const {
        return false;
    }

    /// The printer.print.start parameters that carry this print's tool map, for a firmware that
    /// takes it per print (helix::print_start::takes_tool_slots()). @p tool_slots maps G-code tool
    /// to 0-based slot; the backend names each slot as its firmware numbers it. Empty: the print
    /// starts with its filename alone.
    ///
    /// @note May take mutex_: never call it with that held.
    [[nodiscard]] virtual helix::PrintStartParams
    print_start_params(const std::map<int, int>& /*tool_slots*/) const {
        return {};
    }

    /// This backend's reading of one G-code response line, asked before the generic
    /// error_classify::classify(). nullopt leaves the line to that.
    ///
    /// @warning Every response line comes here, `!!` or not, so each override filters: AFC and
    /// Happy Hare take only `!!` lines (helix::is_bang_line), CFS only the others, since its
    /// give-up messages arrive as plain responses. FILAMENT_MANAGEMENT.md § "Two error channels".
    [[nodiscard]] virtual std::optional<helix::ErrorEvent>
    classify_error(const std::string& /*raw_line*/, const helix::ClassifyContext& /*ctx*/) const {
        return std::nullopt;
    }

    /// The fault that stands now, from status rather than from a console line; nullopt also when a
    /// dialog of the backend's own shows it. Read through AmsState::standing_fault(). Independent
    /// of classify_error(): AFC needs both, since its `!!` comes before it pauses and each catches
    /// what the other misses.
    [[nodiscard]] virtual std::optional<helix::ErrorEvent> current_error() const {
        return std::nullopt;
    }

    /// What reads as failed right now, for a question that must rest on a live report (print
    /// start). Unlike current_error(), it also names a fault a dialog of the backend's own shows.
    /// @p tools_used are the print's tools (empty: unknown); a failure on a head it does not use is
    /// not its question.
    [[nodiscard]] virtual std::optional<std::string>
    live_fault_text(const std::set<int>& /*tools_used*/) const {
        return std::nullopt;
    }

    /// The 0-based lane a fault text names, the way this system's messages label lanes; -1 for
    /// none. AmsState::standing_fault() asks before letting a cause text stand above an action
    /// bound to one lane (RecoveryAction::acts_on_lane).
    [[nodiscard]] virtual int lane_named_in(const std::string& /*text*/) const {
        return -1;
    }

  protected:
    /// The recovery buttons for the current fault, the same for classify_error() and
    /// current_error(). Empty shows the plain error dialog: decide_presentation() picks the one
    /// with recovery by whether there are any, so a default here would add buttons no backend
    /// vetted.
    ///
    /// @warning Called with mutex_ held.
    [[nodiscard]] virtual std::vector<helix::RecoveryAction> build_recovery_actions() const {
        return {};
    }

    /// What a backend with a step model publishes: the action the current step projects to while @p
    /// assigned says an operation runs, else @p assigned. A step index a finished operation left
    /// behind then never reads busy, and a fault always shows.
    [[nodiscard]] static AmsAction project_action(AmsAction assigned,
                                                  std::optional<AmsAction> projected) {
        return projected && ams_action_is_busy(assigned) ? *projected : assigned;
    }

  public:
    /// The id of the heat step. The firmware waits on the nozzle there, so AmsState holds the bar
    /// on it until the nozzle is hot (AmsState::apply_narration_phase_id()).
    static constexpr const char* kHeatPhaseId = "heat";

    /// One step a backend narrates during a tool change.
    struct ToolchangePhase {
        std::string id;    ///< stable key matched from narration, e.g. "brush"
        std::string label; ///< display label (translatable), e.g. "Brush nozzle"
        bool optional;     ///< if true, stays gray/Pending when never narrated this swap
    };

    /// The steps of @p op in order. Empty: the sidebar follows AmsAction, unless the backend
    /// answers IStepOperation.
    [[nodiscard]] virtual std::vector<ToolchangePhase>
    toolchange_phase_template(StepOperationType /*op*/) const {
        return {};
    }

    /// The carriage can hold no tool at all (heads dock), so a current tool of -1 means nothing is
    /// mounted, not that nothing is loaded. Mounting and parking is then never a filament op.
    [[nodiscard]] bool carriage_can_be_empty() const {
        return traits().carriage_can_be_empty;
    }

    /// Every tool is a head that never leaves the machine (IDEX, several hot ends on one carriage):
    /// a tool change only makes another head active, and nothing offers to pick a tool up or park
    /// one. The active head says nothing about filament, nor that the other head is idle: IDEX copy
    /// and mirror print with both.
    [[nodiscard]] bool heads_are_fixed() const {
        return traits().heads_are_fixed;
    }

    /// Load is a firmware feed that cannot tell an inserted strand from a fed one
    /// (toolchanger_addon::ToolFeed), so a head that reads loaded still accepts it.
    [[nodiscard]] bool load_feeds_filament() const {
        return traits().load_feeds_filament;
    }

    /// load_filament() itself clears whatever lane is seated in the target's path, so the planner
    /// sends Load even where needs_unload_before_load() is true. Where heads dock, change_tool()
    /// only mounts a head and cannot stand in for a lane swap.
    [[nodiscard]] bool load_swaps_seated_lane() const {
        return traits().load_swaps_seated_lane;
    }

    /// The refusal load_filament() would give this lane right now, asked without sending, so
    /// plan_load() refuses before any preheat or homing.
    [[nodiscard]] virtual AmsError can_load_lane(int /*slot_index*/) const {
        return AmsErrorHelper::success();
    }

    /// Why this slot's unload is refused, in one line, where the user can act on it; empty when
    /// there is nothing worth saying (nothing is loaded).
    [[nodiscard]] virtual std::string unload_blocked_reason(int /*slot_index*/) const {
        return {};
    }

    /// Why Eject is unavailable for this lane, in one line, or empty.
    [[nodiscard]] virtual std::string eject_unavailable_reason(int /*slot_index*/) const {
        return {};
    }

    /// remaining_weight_g comes from the printer live, so FilamentConsumptionTracker leaves these
    /// slots alone rather than count twice.
    [[nodiscard]] bool tracks_consumption_natively() const {
        return traits().tracks_consumption_natively;
    }

    [[nodiscard]] virtual bool is_filament_loaded() const = 0;

    /// Filament sits in the toolhead that no lane claims, usually left by a canceled operation:
    /// print start warns about it. nullopt when the backend cannot tell.
    [[nodiscard]] virtual std::optional<bool> toolhead_filament_unaccounted() const {
        return std::nullopt;
    }

    /// The question to ask before an unload that names no slot. It has lanes only when filament
    /// sits in the toolhead, the backend cannot name its lane and its command needs one; the answer
    /// goes to unload_filament() (kClearToolheadSlot for "Not sure"). Without lanes,
    /// unload_filament(-1) resolves the lane itself.
    [[nodiscard]] virtual UnloadLaneQuestion unload_lane_question() const {
        return {};
    }

    // Filament path

    /// How the path is drawn: a selector over several gates, lanes merging in a hub, one path per
    /// tool.
    [[nodiscard]] virtual PathTopology get_topology() const = 0;

    /// Each lane's own tube runs to a combiner just above the toolhead, so the canvas draws every
    /// tube the full height into a hub box there, instead of a selector's one output line.
    [[nodiscard]] bool hub_on_toolhead() const {
        return traits().hub_on_toolhead;
    }

    /// The topology of one unit, for a machine that mixes them (Box Turtle and OpenAMS).
    [[nodiscard]] virtual PathTopology get_unit_topology(int unit_index) const {
        (void)unit_index;
        return get_topology();
    }

    /// How far the active filament has got; NONE without one.
    [[nodiscard]] virtual PathSegment get_filament_segment() const = 0;

    /// How far the filament of this slot reaches, loaded or not; NONE for an empty slot.
    [[nodiscard]] virtual PathSegment get_slot_filament_segment(int slot_index) const = 0;

    /// The slot's own toolhead sensor reads filament now, so the path redraws the instant it
    /// changes. False without such a sensor: the path then follows the slot's segment and status.
    /// Never answer it from anything but a sensor.
    [[nodiscard]] virtual bool slot_has_filament_at_toolhead(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /// get_slot_info(i).status says whether slot i is the loaded one, because the firmware
    /// publishes that per slot (AFC's tool_loaded) or the parse derives it in every frame (CFS).
    /// slot_is_actively_loaded() then believes it over the current slot and is_filament_loaded().
    /// Leave it false where the per-slot status is itself derived from those two (Happy Hare, tool
    /// changers): a backend that says true and never marks a slot LOADED shows every slot unloaded.
    /// FILAMENT_MANAGEMENT.md § "Per-Slot Load Authority".
    [[nodiscard]] bool has_per_slot_loaded_authority() const {
        return traits().has_per_slot_loaded_authority;
    }

    /// Why Clear Spool is not this app's to do on the slot (another program owns the link), or
    /// empty.
    [[nodiscard]] virtual std::string clear_spool_refusal(int /*slot_index*/) const {
        return {};
    }

    /// The firmware holds this slot seated and loaded: what the active-lane highlight and Load and
    /// Unload go by. The slot's own status where has_per_slot_loaded_authority(), else the current
    /// slot and is_filament_loaded(), which can name the wrong slot while a change runs (#1194).
    [[nodiscard]] virtual bool slot_is_actively_loaded(int slot_index) const {
        if (has_per_slot_loaded_authority()) {
            return get_slot_info(slot_index).status == SlotStatus::LOADED;
        }
        return slot_index == get_current_slot() && is_filament_loaded();
    }

    /// Filament sits in this slot's toolhead but short of the nozzle: Load stays offered, and
    /// Unload and Purge act on it too. Only for a backend with a presence switch per toolhead, or
    /// one whose unload reaches a head that is not seated.
    [[nodiscard]] virtual bool slot_filament_parked_in_toolhead(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /// The segment the fault is most likely in, from the sensors and the operation; NONE when it
    /// cannot tell.
    [[nodiscard]] virtual PathSegment infer_error_segment() const = 0;

    /// The slot has a sensor before its gate, drawn as a dot on the path.
    [[nodiscard]] virtual bool slot_has_prep_sensor(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /// The slot has its own load sensor between its prep sensor and the hub (AFC's `load`): a
    /// segment of LANE is then its reading, and the canvas draws a band for it.
    [[nodiscard]] virtual bool slot_has_load_sensor(int slot_index) const {
        (void)slot_index;
        return false;
    }

    // Filament operations

    /// The firmware macro behind this backend's load, unload or tool change homes by itself. Such a
    /// G28 is invisible to reject_homing_during_active_print(), and on a printer that probes with
    /// its nozzle it drives into the part, so a PAUSED print refuses the op too (a PRINTING one
    /// refuses it everywhere). Set it only with the macro source in hand: elsewhere, pause, swap
    /// and resume is how a runout is recovered. Not delegates_homing_to_printer().
    [[nodiscard]] bool filament_ops_self_home() const {
        return traits().filament_ops_self_home;
    }

    /// A load or unload of a docked head fetches that head first (WonderMaker ZR), so on a PAUSED
    /// print it hides a tool change and is refused. A plain tool change homes nothing and stays
    /// allowed.
    [[nodiscard]] bool filament_ops_mount_head() const {
        return traits().filament_ops_mount_head;
    }

    /// A PAUSED print refuses load, unload, purge and the other ops that move the toolhead. A tool
    /// change asks filament_ops_self_home() alone (tool_change_print_refusal()).
    [[nodiscard]] bool paused_refuses_filament_ops() const {
        return filament_ops_self_home() || filament_ops_mount_head();
    }

    /// The home inside this backend's load macro is skipped once "xyz" reads homed (zMod's `_G28`),
    /// so a paused, homed job may load (print_blocks_filament_load()). Read only with
    /// filament_ops_self_home(). Set it only with the macro source in hand: an unconditional home
    /// drives the nozzle into the print.
    [[nodiscard]] virtual bool self_home_skipped_when_homed() const {
        return false;
    }

    /// The load macro first unloads what sits in the head, so a paused job refuses this load
    /// wherever it refuses an unload.
    [[nodiscard]] virtual bool load_unloads_toolhead_now() const {
        return false;
    }

    /// The printer's own macros home when needed (AFC with auto_home), so ensure_homed_then() sends
    /// no G28 first. False until that configuration has loaded: at worst one needless G28, never a
    /// missing home. Not filament_ops_self_home().
    [[nodiscard]] virtual bool delegates_homing_to_printer() const {
        return false;
    }

    /// Load needs a slot picked first, so the filament panel opens the AMS panel. False in bypass,
    /// where the user feeds the filament and the macro runs at once.
    [[nodiscard]] virtual bool requires_slot_selection_for_load() const {
        return !is_bypass_active();
    }

    /// Loading @p target_slot must first unload or cut what is there: filament at the nozzle, or a
    /// slot engaged. Override where the current slot does not mean filament at the nozzle (a K1 CFS
    /// preloads one). Always false for a slot whose path no other shares
    /// (slot_has_independent_path()): loading tool 3 never unloads tool 1. @p target_slot -1 when
    /// none is resolved.
    [[nodiscard]] virtual bool needs_unload_before_load(const AmsSystemInfo& info,
                                                        int target_slot) const {
        if (slot_has_independent_path(info, target_slot)) {
            return false;
        }
        return info.filament_loaded || info.current_slot >= 0;
    }

    /// No other lane shares @p target_slot's route to its nozzle. Per lane, since a MIXED unit has
    /// lanes wired straight to their own extruder beside lanes merged through a hub. In order:
    /// AmsUnit::lane_is_hub_routed, only on a MIXED unit, where an unknown lane counts as shared
    /// (on a uniform unit its `false` for "not parsed yet" would skip a needed unload);
    /// get_unit_topology(); get_topology() when no unit covers the slot.
    ///
    /// @warning Never call it, or needs_unload_before_load(), with mutex_ held: get_unit_topology()
    /// may take it. CFS may: its topology is constant.
    [[nodiscard]] bool slot_has_independent_path(const AmsSystemInfo& info, int target_slot) const {
        const int unit_pos = info.get_unit_position_for_slot(target_slot);
        if (unit_pos < 0) {
            return get_topology() == PathTopology::PARALLEL;
        }

        const PathTopology topology = get_unit_topology(unit_pos);
        if (topology != PathTopology::MIXED) {
            return topology == PathTopology::PARALLEL;
        }

        const AmsUnit& unit = info.units[static_cast<size_t>(unit_pos)];
        const int lane = target_slot - unit.first_slot_global_index;
        if (lane < 0 || lane >= static_cast<int>(unit.lane_is_hub_routed.size())) {
            return false;
        }
        return !unit.lane_is_hub_routed[static_cast<size_t>(lane)];
    }

    // AmsSubscriptionBackend implements the operations as `final`: it checks, claims, and calls the
    // do_* hook a backend writes. Only AmsBackendMock overrides them here.

    /// Feeds the slot's filament to the nozzle. Success means it was sent; kEventLoadComplete or
    /// kEventError follows.
    virtual AmsError load_filament(int slot_index) = 0;

    /// load_filament() that measures the heat the filament takes from the nozzle on the way.
    /// Offered where supports_measured_load().
    virtual AmsError load_filament_measured(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::not_supported("Measured load");
    }

    [[nodiscard]] virtual bool supports_measured_load() const {
        return false;
    }

    /// Takes the slot's filament back out of the toolhead. For "whatever is loaded" call
    /// unload_active_filament(). A backend still gets a negative slot from it when nothing says
    /// which is active, and its override says what that does.
    virtual AmsError unload_filament(int slot_index) = 0;

    // Heads: a head is a nozzle filament is fed into. None of these read the current tool or slot;
    // which head is mounted is never an input to a filament op.

    /// One on a shared toolhead.
    [[nodiscard]] virtual int filament_head_count() const {
        return 1;
    }

    /// The head @p slot feeds, or nullopt (a negative slot, a source routed to no head). @p slot
    /// comes from this backend, so the default checks no slot count.
    [[nodiscard]] virtual std::optional<int> head_for_slot(int slot) const {
        if (slot < 0) {
            return std::nullopt;
        }
        return 0;
    }

    /// Whether @p head's load and unload are automatic, manual or unavailable, with the reason.
    [[nodiscard]] virtual HeadFilamentOps head_filament_ops(int head) const;

    /// @p head holds filament an unload would act on; nullopt when nothing can tell. Never "is it
    /// mounted".
    [[nodiscard]] virtual std::optional<bool> head_has_filament(int head) const {
        if (head != 0) {
            return std::nullopt;
        }
        return is_filament_loaded();
    }

    /// How many heads one load or unload may name. Above one the backend implements the batch
    /// calls.
    [[nodiscard]] virtual int max_heads_per_filament_op() const {
        return 1;
    }

    /// The slot @p head is fed from: the lane whose mapped tool is @p head and which feeds that
    /// head, or nullopt. @p info is the caller's get_system_info(), so the backend is not read
    /// twice.
    [[nodiscard]] virtual std::optional<int> head_source_slot(int head,
                                                              const AmsSystemInfo& info) const;

    /// A batch this process sent is still unverified, so cleanup at connect leaves the firmware's
    /// interlock alone; without one, an earlier session stranded it.
    [[nodiscard]] virtual bool filament_batch_in_flight() const {
        return false;
    }

    /// Load several slots as one operation, on a printer whose firmware orders the feeds itself.
    /// One check and one claim cover the batch.
    virtual AmsError load_filament_batch(const std::vector<int>& slots) {
        (void)slots;
        return AmsErrorHelper::not_supported("Batch filament load");
    }

    /// load_filament_batch(), unloading.
    virtual AmsError unload_filament_batch(const std::vector<int>& slots) {
        (void)slots;
        return AmsErrorHelper::not_supported("Batch filament unload");
    }

    /// Why a slot cannot take an operation now. A lane can be eligible for one direction only.
    enum class FilamentOpEligibility {
        Eligible,
        Empty,             ///< no filament in the lane
        AlreadyLoaded,     ///< load requested on a head that is already loaded
        NotLoaded,         ///< unload requested on a head with nothing at the nozzle
        FeederUnavailable, ///< module absent or not in automatic mode
        SensorDisabled,    ///< load needs the head's motion sensor enabled
        Busy,              ///< transient or unrecognised channel state
        Error,             ///< the feeder reports a fault
        NotSupported,      ///< the backend refuses this operation on this lane
    };

    /// Whether the slot can take a load (@p load) or an unload. Eligible for a backend that cannot
    /// see its lanes. filament_op_eligibility_reason() words the answer.
    [[nodiscard]] virtual FilamentOpEligibility slot_op_eligibility(int slot_index,
                                                                    bool load) const {
        (void)slot_index;
        (void)load;
        return FilamentOpEligibility::Eligible;
    }

    /// Unload the slot that is active, read once here: a backend that read it again could act on
    /// another slot than the one the user saw. -1 goes to unload_filament() when none is known.
    AmsError unload_active_filament();

    /// Move the selector to the slot without loading.
    virtual AmsError select_slot(int slot_index) = 0;

    /// The whole change, as T{n} does it: unload, then load. kEventToolChanged or kEventError
    /// follows.
    virtual AmsError change_tool(int tool_number) = 0;

    /// The G-code a generated print sends to put @p tool's head on the carriage without moving
    /// filament: T<n>, or the head-only command where T<n> also loads a lane. Empty where none can.
    [[nodiscard]] virtual std::string head_select_gcode(int tool) const {
        return tool < 0 ? std::string() : "T" + std::to_string(tool); // DISPLAY_NUMBERING_OK: gcode
    }

    // Recovery

    /// Bring the system back from a fault (Happy Hare: MMU_RECOVER).
    virtual AmsError recover() = 0;

    /// Return the system to a known good state (Happy Hare: MMU_HOME, AFC: AFC_RESET).
    virtual AmsError reset() = 0;

    /// reset() moves filament, so a running print grays the Reset button. Happy Hare's MMU_HOME
    /// unloads before it homes the selector. Elsewhere Reset clears a fault, which the user needs
    /// during a job: set this only when the command is known to move filament.
    [[nodiscard]] bool reset_moves_filament() const {
        return traits().reset_moves_filament;
    }

    /// Whether the sidebar's Reset means anything here. False where recovery already covers it (a
    /// tool changer) or it would do nothing (the Snapmaker U1).
    [[nodiscard]] bool supports_reset() const {
        return traits().supports_reset;
    }

    /// reset() has a command to send on this machine: one backend can drive machines with and
    /// without it.
    [[nodiscard]] virtual bool reset_available() const {
        return true;
    }

    /// recover() has a command to send on this machine.
    [[nodiscard]] virtual bool recover_available() const {
        return true;
    }

    /// Drop a fault that stays on show. Never moves filament, and never cancels an operation, which
    /// on some firmware is CANCEL_PRINT: it is called during a print and from idle alike. Callers
    /// pass the slot they mean or -1; AFC clears system-wide and Happy Hare per gate. Without a
    /// fault it succeeds and sends nothing.
    virtual AmsError clear_fault(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::success();
    }

    /// reset() clears the standing fault and its command does what clear_fault()'s would, so a
    /// caller about to reset skips the clear.
    [[nodiscard]] virtual bool reset_retires_fault() const {
        return false;
    }

    [[nodiscard]] bool supports_recover_with_state() const {
        return traits().supports_recover_with_state;
    }

    /// Push the lane's filament back out of the unit so the spool can be taken off (AFC:
    /// LANE_UNLOAD).
    virtual AmsError eject_lane(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::not_supported("Lane eject not supported");
    }

    [[nodiscard]] virtual bool supports_lane_eject() const {
        return false;
    }

    [[nodiscard]] bool supports_lane_preload() const {
        return traits().supports_lane_preload;
    }

    /// eject_lane() works on a lane that reads empty: a cold retract that ignores the sensor, for a
    /// snapped piece stuck in the lane.
    [[nodiscard]] bool supports_force_eject() const {
        return traits().supports_force_eject;
    }

    /// eject_lane() on the loaded lane unloads it first, so its menu offers Eject beside Unload.
    [[nodiscard]] bool ejects_loaded_lane() const {
        return traits().ejects_loaded_lane;
    }

    /// The firmware refuses the cold lane ops (Eject, Recover) during a print too, so they gray
    /// with it. They move no toolhead, and every other backend keeps them. AFC's cmd_LANE_UNLOAD
    /// checks is_printing() first, in every version read (#1258).
    [[nodiscard]] bool cold_lane_ops_refused_during_print() const {
        return traits().cold_lane_ops_refused_during_print;
    }

    /// The slot can be unloaded from the toolhead: gates Unload, and Load where it is true. By
    /// default any present slot where each tool has its own toolhead, else only the LOADED one. The
    /// U1 goes by its channel state, since its motion sensor stays true after an unload; a tool
    /// changer by the mounted tool, since a docked head always reads present (#1199); AD5X IFS by
    /// the slot the firmware names, so a runout that clears the head sensor keeps Unload (#995).
    /// The toolhead sensor reads filament while no lane claims it, and this backend can heat, cut
    /// and retract without one. Decides what the warning before a print advises and whether Unload
    /// is offered there. False unless shown to work: pulling by hand is only right where the
    /// hardware cannot do it.
    [[nodiscard]] virtual bool can_clear_unaccounted_toolhead() const {
        return traits().can_clear_unaccounted_toolhead;
    }

    /// The unload_filament() target that clears filament no lane claims, with
    /// can_clear_unaccounted_toolhead(): the active head, or the bypass slot where the lane-free
    /// clear is the bypass unload.
    [[nodiscard]] virtual int unaccounted_toolhead_clear_slot() const {
        return -1;
    }

    [[nodiscard]] virtual bool can_unload_from_toolhead(int slot_index) const {
        const SlotInfo slot = get_slot_info(slot_index);
        if (get_topology() == PathTopology::PARALLEL) {
            return slot.is_present();
        }
        return slot.status == SlotStatus::LOADED;
    }

    /// Unload on this slot is a heated toolhead unload, not a cold lane eject: it decides the
    /// menu's word and the command. @p loaded_hint is the menu's own answer. AD5X IFS goes by the
    /// seated channel, so a lane that is not seated reads "Eject" whatever the hint says.
    [[nodiscard]] virtual bool slot_unloads_to_toolhead(int slot_index, bool loaded_hint) const {
        (void)slot_index;
        return loaded_hint;
    }

    /// select_gate() is implemented (selector machines).
    [[nodiscard]] bool supports_gate_select() const {
        return traits().supports_gate_select;
    }

    /// check_gate() and check_all_gates() are implemented.
    [[nodiscard]] bool supports_gate_check() const {
        return traits().supports_gate_check;
    }

    /// Abort what runs now, where the firmware can.
    virtual AmsError cancel() = 0;

    /// Klipper is ready again after a restart, which ended every operation: drops a busy action to
    /// IDLE with whatever the backend tracks of it. Sends nothing and reports no outcome; ERROR and
    /// PAUSED stay, since those wait on the user. From AmsState's klippy_state observer.
    virtual void on_klipper_restarted() {}

    /// Klipper turned ready, by the first connect or a restart (then after on_klipper_restarted());
    /// never while it stays ready. A backend started with Klipper already ready gets no call, so it
    /// sends what it owes from start() too.
    virtual void on_klippy_ready() {}

    /// Klipper left ready: whatever its next start writes over still stands.
    virtual void on_klippy_not_ready() {}

    /// The Moonraker connection dropped: nothing sent before is answered any more. A backend that
    /// sequences an operation itself ends it here.
    virtual void on_connection_lost() {}

    /// cancel() can reach what runs now. False while it would queue behind the operation, so no
    /// Abort is offered.
    [[nodiscard]] virtual bool can_cancel_operation() const {
        return true;
    }

    /// The lane records have been read since the store opened. Lane editing waits for it: an
    /// earlier edit would be written over records nobody has seen. True without a store.
    [[nodiscard]] virtual bool lane_records_ready() const {
        return true;
    }

    // Before a resume

    /// Runs on the main thread. Success goes on to RESUME; anything else stops and is shown.
    using ResumeReadyCallback = std::function<void(const AmsError&)>;

    /// Whatever the machine needs before the caller sends RESUME (heat, engage a motor, prime). @p
    /// slot_index is the slot to resume on, -1 for none. Calls @p on_ready exactly once; the
    /// default at once.
    virtual void prepare_for_resume(int slot_index, ResumeReadyCallback on_ready) {
        (void)slot_index;
        if (on_ready) {
            on_ready(AmsErrorHelper::success());
        }
    }

    // Slots and their spools

    /// Store a person's edit where this backend keeps edits, and write it to the firmware. Only
    /// commit_user_edit() calls it, with the edit already Pending on the lane; an error withdraws
    /// it.
    virtual AmsError apply_user_edit(int slot_index, const SlotInfo& info) = 0;

    /// Take off @p edit, the Pending record of an edit, every field nothing on this backend ever
    /// states back, and put the rest in the form its echo has: a field nothing answers holds the
    /// lane until the pending timeout. Takes mutex_.
    virtual void narrow_edit_to_echoes(helix::ams::Observation& edit) const {
        (void)edit;
    }

    /// The lane was written from outside (an edit filed, a Spoolman record fetched or dropped) and
    /// no frame may follow, so paint the slot from it now. Nothing for a backend that keeps no such
    /// slot. Takes mutex_.
    virtual void repaint_slot_from_lane(int slot_index) {
        (void)slot_index;
    }

    /// A person's edit of a slot, whole: files it Pending on the lane, so it shows at once, and
    /// sends it with apply_user_edit(). The write's echo, a failure or kPendingWriteTimeout ends
    /// the Pending record; a refused edit takes it back, and one marked AmsError::partially_applied
    /// keeps it. The Spoolman server, the identity cache and AmsState's own sync belong to
    /// AmsState::commit_slot_edit().
    ///
    /// A different spool takes the catalog pick off the slot. An unchanged mapped_tool leaves the
    /// lane on the tool it serves now, however old @p original is. A linked spool keeps its
    /// material, brand, name and vendor (keep_spool_owned_identity()); an edit that moved one is
    /// applied without it and answers a partially_applied WRONG_STATE.
    ///
    /// @warning Call without mutex_.
    /// @param original   the slot as the editor opened on it
    /// @param info       the slot as the editor committed it
    AmsError commit_user_edit(int slot_index, const SlotInfo& original, const SlotInfo& info);

    /// A metered weight, from the consumption tracker or Spoolman. Never touches or sends material
    /// or color: on a firmware that stores both together, that would write an old material back
    /// over a new one (#981). Not virtual: here is where every weight is filed on the lane.
    ///
    /// @param total_weight_g below 0 leaves it
    /// @param persist also save it, not just show it
    void update_slot_weight(int slot_index, float remaining_weight_g, float total_weight_g,
                            bool persist);

    /// The backend half of update_slot_weight(), with the reading already on the lane. By default
    /// repaints the slot and hands @p persist to persist_slot_weight(). Never calls
    /// apply_user_edit(), which would send identity to the firmware.
    virtual void update_slot_weight_impl(int slot_index, float remaining_weight_g,
                                         float total_weight_g, bool persist) {
        repaint_slot_from_lane(slot_index);
        if (persist) {
            persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
        }
    }

    /// Save a slot's weight and nothing else: on the stored record, whose identity stands, and in
    /// whatever weight store the firmware keeps.
    virtual void persist_slot_weight(int slot_index, float remaining_weight_g,
                                     float total_weight_g) {
        (void)slot_index;
        (void)remaining_weight_g;
        (void)total_weight_g;
    }

    /// Save what the lane's Spoolman record states into the slot's stored record, so a restart
    /// loads what the server last said. Nothing for a lane without one.
    void persist_external_identity(int slot_index);

    /// The backend half of persist_external_identity(). Writes nothing to the firmware: this is no
    /// edit.
    virtual void persist_external_identity_impl(int slot_index,
                                                const helix::ams::Observation& spoolman) {
        (void)slot_index;
        (void)spoolman;
    }

    /// Aim a tool at a slot, on purpose. Not virtual: every such choice is recorded here, and
    /// nothing could tell it from a default by the numbers later (tool_mapping_origin()).
    AmsError set_tool_mapping(int tool_number, int slot_index);

    /// The refusal set_tool_mapping() would give, asked without sending. Every
    /// set_tool_mapping_impl() starts from it.
    [[nodiscard]] virtual AmsError can_set_tool_mapping(int tool_number, int slot_index) const = 0;

    /// What stands behind get_tool_mapping(): the printer, when it echoes its table; the user, when
    /// a tool aimed here still sits where it was put; else Unvouched.
    [[nodiscard]] helix::printer::ToolMappingOrigin tool_mapping_origin() const;

    /// Forget what the user said of a lane: resets it to what the machine reports, erases its
    /// stored record and announces the slot. AmsState::commit_slot_edit() owns the other half of
    /// Clear Spool, the Spoolman unlink and the ToolState clear. Takes mutex_.
    virtual void clear_slot_override(int slot_index) {
        (void)slot_index;
    }

    /// The spool in the lane is another one, and its record is dropped: an edit made for the old
    /// spool puts nothing back when the printer refuses it. Not for Clear Spool, whose own edit the
    /// printer can refuse with the spool still there. Takes mutex_.
    virtual void on_spool_replaced(int slot_index) {
        (void)slot_index;
    }

    /// An edit can give a lane several colors: a record of ours keeps the list and its mode.
    /// Elsewhere only a linked Spoolman spool can.
    [[nodiscard]] virtual bool stores_multi_color() const {
        return false;
    }

    /// The bypass spool's record lives among this backend's lane records. AmsState asks the primary
    /// backend, and keeps it in lane_data itself when that says no.
    [[nodiscard]] virtual bool holds_bypass_record() const {
        return false;
    }

    /// How many reads of the lane records have been filed: two answers tell a caller whether a
    /// fresh read came in between.
    [[nodiscard]] virtual uint64_t lane_record_reads() const {
        return 0;
    }

    /// The lane records, the bypass record among them, are kept outside lane_data, where AmsState
    /// does not read.
    [[nodiscard]] virtual bool lane_records_private() const {
        return false;
    }

    /// The bypass spool's record as last read.
    [[nodiscard]] virtual std::optional<helix::ams::FilamentSlotOverride> bypass_record() const {
        return std::nullopt;
    }

    /// Write @p record as the bypass spool's lane record, or delete it when null. A failure
    /// withdraws the bypass lane's pending edit; the read after a write files the echo, and a
    /// deletion that lands acknowledges it.
    virtual void publish_external_spool_lane(const helix::ams::FilamentSlotOverride* record) {
        (void)record;
    }

    // Bypass: an external spool feeds the toolhead past the unit

    /// See AmsSystemInfo::supports_bypass. The current slot reads -2 while it is on.
    virtual AmsError enable_bypass() {
        return AmsErrorHelper::not_supported("Bypass");
    }

    virtual AmsError disable_bypass() {
        return AmsErrorHelper::not_supported("Bypass");
    }

    [[nodiscard]] virtual bool is_bypass_active() const {
        return false;
    }

    /// What the firmware reports of its external spool holder: presence (SlotInfo::status) and any
    /// spool data. nullopt when it reports nothing, which does not mean empty.
    [[nodiscard]] virtual std::optional<SlotInfo> external_spool_reading() const {
        return std::nullopt;
    }

    // Environment zones

    /// What the user can watch and maybe drive, one zone per enclosure or per lane. By default a
    /// unit with its own sensor is one zone, sensors per slot make one each, and a unit with
    /// neither sensor nor dryer (IDryer) has none. Override for a heater per lane. @p unit -1 is
    /// every zone; ordered by unit, then lowest gate.
    [[nodiscard]] virtual std::vector<helix::printer::EnvironmentZone>
    get_environment_zones(int unit = -1) const;

    // Endless spool

    /// Whether endless spool exists here, is on, and can be changed. The only place that answers
    /// it; AmsSystemInfo::endless_spool_enabled only carries the value. Takes mutex_.
    [[nodiscard]] virtual helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const {
        return {};
    }

    /// Which slots stand in for which, as groups. For one backup per slot use
    /// endless_spool_backup_edges() or endless_spool_backup_for(); for a SlotRegistry,
    /// endless_spool_config_from_edges(slots_.backup_edges()) builds it. Takes mutex_.
    [[nodiscard]] virtual helix::printer::EndlessSpoolConfig get_endless_spool_config() const {
        return {};
    }

    /// The slot a runout of @p slot continues from, -1 for none, nullopt when the firmware only
    /// picks at the runout. By default get_endless_spool_config()'s answer, where the user can edit
    /// it or the backend publishes one. Takes mutex_.
    [[nodiscard]] virtual std::optional<int> runout_backup_for(int slot) const;

    /// Set one slot's backup, or clear it with -1. Not virtual, so every refusal is worded once;
    /// apply_endless_spool_backup() sends. Call without mutex_.
    AmsError set_endless_spool_backup(int slot_index, int backup_slot);

    /// Switch endless spool on or off, where EndlessSpoolCapabilities::switchable. Not virtual, as
    /// set_endless_spool_backup(). Call without mutex_.
    AmsError set_endless_spool_enabled(bool enabled);

    /// Whether @p backup_slot may stand in for @p slot_index: the polymer (materials_compatible()),
    /// then the grade (grades_match()), so a filled variant is GradeDiffers. A lane without a
    /// material stays eligible. AD5X IFS overrides with its firmware's rule: same material, same
    /// color, filament present. Takes mutex_.
    [[nodiscard]] virtual helix::printer::BackupEligibility
    endless_spool_backup_eligibility(int slot_index, int backup_slot) const;

    /// Clear every backup, going on past a failure; answers the first one. Happy Hare has a command
    /// for it. Call without mutex_.
    virtual AmsError reset_endless_spool();

  protected:
    /// Sends an accepted backup change; the checks are done. Changes no copy of the mapping before
    /// the send is accepted. Called without mutex_.
    virtual AmsError apply_endless_spool_backup(int slot_index, int backup_slot) {
        (void)slot_index;
        (void)backup_slot;
        return AmsErrorHelper::not_supported("Endless spool");
    }

    /// Sends an accepted switch. Called without mutex_.
    virtual AmsError apply_endless_spool_enabled(bool enabled) {
        (void)enabled;
        return AmsErrorHelper::not_supported("Endless Spool");
    }

    /// How many slots the relation spans: get_system_info().total_slots, 0 before the slots are
    /// known, which reads as not ready. Takes mutex_.
    [[nodiscard]] int endless_spool_slot_count() const;

  public:
    // Tool mapping

    /// The slot of each tool, by tool number. Empty without a mapping.
    [[nodiscard]] virtual std::vector<int> get_tool_mapping() const {
        return {};
    }

    /// The firmware puts its routing back to tool n on slot n when a print ends. A reprint whose
    /// routing is unknown can then still say which slots it uses
    /// (IPrintRouting::build_unrouted_preprint_gcode()).
    [[nodiscard]] bool print_routing_resets_to_identity() const {
        return traits().print_routing_resets_to_identity;
    }

    /// The printer states its tool mapping back, so a caller can wait for proof that a change
    /// arrived. get_tool_mapping() alone is none: it also holds what we sent. Every mapping the
    /// firmware states then advances firmware_tool_mapping_generation(). False makes callers take a
    /// sent command as delivered, rather than wait for a proof that never comes (#1270).
    [[nodiscard]] virtual bool reports_firmware_tool_mapping() const {
        return false;
    }

    /// Counts the mappings the printer stated, never our own writes.
    [[nodiscard]] virtual uint64_t firmware_tool_mapping_generation() const {
        return 0;
    }

    /// The printer has stated its table at least once; before that get_tool_mapping() holds
    /// defaults and our own writes.
    [[nodiscard]] bool firmware_reported_tool_mapping() const;

#if HELIX_HAS_TOOL_MAP_EDITOR
    // The Tool Map editor

    /// How aiming one tool moves the others: Swap where the command trades two lanes' tools
    /// (BackendTraits::remap_swaps_lanes, AFC SET_MAP), else Assign. The editor previews with it.
    [[nodiscard]] helix::printer::ToolRemapShape tool_remap_shape() const {
        return traits().remap_swaps_lanes ? helix::printer::ToolRemapShape::Swap
                                          : helix::printer::ToolRemapShape::Assign;
    }

    /// The configured defaults Reset stages; nullopt offers no Reset.
    [[nodiscard]] virtual std::optional<helix::printer::ToolMapState> tool_map_defaults() const {
        return std::nullopt;
    }

    /// The tool half may be edited: the backend owns a tool table and would accept T0 on its
    /// current lane.
    [[nodiscard]] bool tool_map_tools_editable() const;

    /// The live routing in the editor's shape: get_tool_mapping() and endless_spool_draft_vector().
    [[nodiscard]] helix::printer::ToolMapState tool_map_state() const;

    /// Send an edited map, only the halves that differ from tool_map_state(). Not virtual: every
    /// changed tool and every backup is checked before anything goes out, so a refusal sends
    /// nothing, and each tool counts as aimed on purpose. Call without mutex_.
    AmsError apply_tool_map(const helix::printer::ToolMapState& target);

  protected:
    /// Sends the tool half, already checked: set_tool_mapping_impl() per changed tool by default.
    virtual AmsError apply_tool_mapping_batch(const std::vector<int>& target);

    /// Sends the endless-spool half in endless_spool_draft_vector()'s shape, already checked:
    /// apply_endless_spool_backup() per changed slot by default. A Group backend overrides.
    virtual AmsError apply_endless_spool_batch(const std::vector<int>& target);
#endif // HELIX_HAS_TOOL_MAP_EDITOR

  public:
    // Device actions

    /// The sections the actions are grouped under.
    [[nodiscard]] virtual std::vector<helix::printer::DeviceSection> get_device_sections() const {
        return {};
    }

    [[nodiscard]] virtual std::vector<helix::printer::DeviceAction> get_device_actions() const {
        return {};
    }

    /// Run an action of get_device_actions(). @p value is what a toggle, slider or dropdown was set
    /// to.
    virtual AmsError execute_device_action(const std::string& action_id,
                                           const std::any& value = {}) {
        (void)action_id;
        (void)value;
        return AmsErrorHelper::not_supported("Device actions");
    }

    /// Called once with the outcome of a tracked device action, on the main thread.
    using DeviceActionDone = std::function<void(const AmsError& result)>;

    /// execute_device_action() for an action the printer answers later (a calibration, a tool
    /// cycle, a setting it can refuse). The answer says whether it was sent, @p on_done how it
    /// ended, which is not called when the send is refused.
    virtual AmsError run_device_action(const std::string& action_id, const std::any& value,
                                       DeviceActionDone on_done) {
        AmsError result = execute_device_action(action_id, value);
        if (result.success() && on_done) {
            on_done(result);
        }
        return result;
    }

    /// The firmware's own nozzle call for one head, of a nozzle_size::ChangePlan of kind VendorRpc:
    /// @p params as the plan made them.
    virtual AmsError change_nozzle(const nlohmann::json& params, DeviceActionDone on_done) {
        (void)params;
        (void)on_done;
        return AmsErrorHelper::not_supported("Nozzle size");
    }

    /// A run_device_action() is out and has not ended. Filament ops and other actions that move the
    /// machine are refused until then.
    [[nodiscard]] virtual bool device_action_running() const {
        return false;
    }

    // What this backend can do

    /// Who moves a file's tools to the lanes the user picked.
    ///
    /// - None: no routing (single extruder, no filament system)
    /// - Native: the backend's own table; the file stays as it is
    /// - GcodeRewrite: HelixScreen rewrites the T commands in the file, where the firmware has no
    ///   table (a tool changer on its own T<n> macros)
    /// - PrePrintSend: commands sent before PRINT_START (Snapmaker U1: SET_PRINT_USED_EXTRUDERS,
    ///   SET_PRINT_EXTRUDER_MAP)
    enum class RemapStrategy { None, Native, GcodeRewrite, PrePrintSend };

    [[nodiscard]] virtual RemapStrategy get_remap_strategy() const {
        return RemapStrategy::None;
    }

    /// The remap strategy works right now: the firmware object it writes through has been found
    /// (AD5X IFS: `_IFS_VARS`). Ask helix::printer::can_remap(), since this is also true for a
    /// backend that never remaps. Takes mutex_ where the answer needs it.
    [[nodiscard]] virtual bool remap_ready() const {
        return true;
    }

    /// get_tool_mapping() is a real table that ToolState should follow. Not the same as being able
    /// to remap: the U1 remaps before each print and has no table, since its extruders are
    /// independent.
    [[nodiscard]] virtual bool owns_tool_mapping_table() const {
        return false;
    }

    /// A lane answers to one G-code tool at most, so two of a file's tools on one lane cannot both
    /// print from it and print start refuses such a map (gate_shared_lane_remap()).
    [[nodiscard]] virtual bool lane_answers_to_one_tool() const {
        return false;
    }

    /// T<n> loads the lane its map names, so no head is ever called by a tool number
    /// (helix::head_identity()). A tool changer's tools are its heads and answer false. Asked only
    /// of a backend with a table.
    [[nodiscard]] virtual bool tool_numbers_name_lanes() const {
        return owns_tool_mapping_table();
    }

    /// An idle lane that goes empty needs nothing from the user, since the firmware loads and
    /// unloads by itself (Snapmaker U1): no runout guidance then. A runout during a print is
    /// another path.
    [[nodiscard]] bool should_suppress_idle_runout_modal() const {
        return traits().should_suppress_idle_runout_modal;
    }

    /// This backend raises its own runout fault, with recovery buttons, through classify_error() or
    /// current_error(), so the generic runout dialog stands down. Set it only if it does: nothing
    /// else would tell the user.
    [[nodiscard]] bool raises_runout_fault() const {
        return traits().raises_runout_fault;
    }

    /// That fault is on screen while the job still holds the machine, so the toast at the sensor's
    /// edge would only repeat it. False where the fault comes later than the sensor (AD5X IFS), or
    /// nothing would show in between.
    [[nodiscard]] bool raises_runout_fault_during_job() const {
        return traits().raises_runout_fault_during_job;
    }

    /// The firmware parks filament off the toolhead between prints, so the toolhead sensor going
    /// empty then is no event for the user.
    [[nodiscard]] bool parks_filament_off_toolhead_when_idle() const {
        return traits().parks_filament_off_toolhead_when_idle;
    }

    /// The firmware reports a bypass whether or not the user has one wired up, so the path hides
    /// its node while it is off, unless the setting shows it always.
    [[nodiscard]] bool bypass_is_virtual() const {
        return traits().bypass_is_virtual;
    }

    /// One tap may send a second command the action needs first (unload, then enable the bypass).
    /// False for AFC and Happy Hare, whose users have a console and expect only what they asked for
    /// (#1229); others have no other way to get there.
    [[nodiscard]] bool allows_implicit_chaining() const {
        return traits().allows_implicit_chaining;
    }

    /// Slots sit in a shared tray, drawn in the detail view. A tool changer has none.
    [[nodiscard]] bool has_physical_tray() const {
        return traits().has_physical_tray;
    }

    /// The slot status speaks of filament. Where it means something else (a tool changer's dock),
    /// the check before a print reads a RUNOUT sensor mapped to the slot instead.
    [[nodiscard]] bool slot_status_tracks_filament() const {
        return traits().slot_status_tracks_filament;
    }

    /// Hide the slot's T badge. It is the only thing in a slot that says which T number it answers
    /// to once ASSIGN_TOOL has moved one, so weigh that against the clutter.
    [[nodiscard]] bool should_hide_slot_tool_badge() const {
        return traits().should_hide_slot_tool_badge;
    }

    /// The word the hardware uses for one filament position. Composed with a 1-based number.
    [[nodiscard]] helix::ui::LaneNoun lane_noun() const {
        return traits().lane_noun;
    }

    /// The name the hardware prints on the lane; empty where it numbers them (lane_label()).
    [[nodiscard]] virtual std::string lane_name(int global_slot) const {
        (void)global_slot;
        return {};
    }

    /// The name a tag reader reports the lane by (SPEC.md §2.4), empty without one. Called without
    /// mutex_.
    [[nodiscard]] virtual std::string tag_lane_name(int slot_index) const {
        return lane_name(slot_index);
    }

    /// The word the hardware uses for the printing end, where it differs from lane_noun().
    [[nodiscard]] helix::ui::LaneNoun tool_noun() const {
        return traits().tool_noun;
    }

    /// How this printer numbers its tools where a number stands alone ("1" or "T0").
    [[nodiscard]] helix::ui::ToolNumberStyle tool_number_style() const {
        return traits().tool_number_style;
    }

    /// tool_number_style() with the printer's Tool Numbers setting applied, as this backend's
    /// messages spell a tool.
    [[nodiscard]] helix::ui::ToolNumberStyle display_tool_number_style() const {
        return helix::ui::tool_number_style_with_setting(tool_number_style());
    }

    /// The user takes filament out by hand (cut at the head, pull), and no command changes that:
    /// surfaces say so instead of heating. unload_filament() may still mean something else (a tool
    /// changer unmounts).
    [[nodiscard]] virtual bool unload_is_manual() const {
        return false;
    }

    /// One spool per tool, with no shared hub: a runout cannot be solved by swapping spools, and
    /// the active spool is assigned to the tool.
    [[nodiscard]] bool supports_per_tool_spool_assignment() const {
        return is_tool_changer(get_type());
    }

#ifdef HELIX_ENABLE_MOCKS
    /// This as the mock whose simulator hook MoonrakerManager wires up. The firmware builds without
    /// RTTI, so no dynamic_cast.
    [[nodiscard]] virtual AmsBackendMock* as_mock() {
        return nullptr;
    }
#endif

    /// PrintStartController sends IPrintRouting::build_preprint_gcode() and waits for it before
    /// every print, also one without a remap. The U1 refuses those commands during a print, and
    /// without them it feeds and raises a false runout.
    [[nodiscard]] bool requires_preprint_send() const {
        return traits().requires_preprint_send;
    }

    /// load_filament() heats the nozzle by itself, so the UI does not preheat.
    [[nodiscard]] bool supports_auto_heat_on_load() const {
        return traits().supports_auto_heat_on_load;
    }

    /// unload_filament() heats by itself, or moves nothing through the hot end.
    /// unload_heats_hotend() answers for one unload.
    [[nodiscard]] bool supports_auto_heat_on_unload() const {
        return traits().supports_auto_heat_on_unload;
    }

    /// unload_filament(@p slot_index) heats by itself, since one backend can send a macro that
    /// heats for one slot and a bare retract for another. True only where the G-code or the
    /// firmware's documented behavior shows it: a wrong true runs a cold extrude, a wrong false a
    /// second wait.
    [[nodiscard]] virtual bool unload_heats_hotend(int slot_index) const {
        (void)slot_index;
        return supports_auto_heat_on_unload();
    }

    /// Nothing shows between the user's tap and the firmware starting, so the sidebar holds its own
    /// action until the backend reports one, fails, or the hold runs out
    /// (AmsState::hold_optimistic_action).
    [[nodiscard]] bool holds_optimistic_action() const {
        return traits().holds_optimistic_action;
    }

    /// The UI starts a preheat and will then load or unload, with holds_optimistic_action(). A
    /// fault from before is what the user retries past: it neither ends the held action nor shows
    /// again.
    virtual void note_operation_pending() {}

    /// The operation note_operation_pending() announced will not run, so that fault stands again.
    virtual void note_operation_abandoned() {}

    /// The firmware showed the last failure itself, as a coded fault GcodeErrorRouter decodes, so
    /// no second dialog. Until the next operation.
    [[nodiscard]] virtual bool failure_reported_by_firmware() const {
        return false;
    }

    /// An unload is always a whole operation, never the first half of a swap, so the step bar shows
    /// the unload's own steps. Where every lane has its own toolhead and nothing follows an unload;
    /// a tool changer's dock is followed by a pick and leaves this false.
    [[nodiscard]] bool unloads_stand_alone() const {
        return traits().unloads_stand_alone;
    }

    /// The firmware is the authority for a lane's material and color, so a linked spool never
    /// overrides them. The editor shows what the lane holds and names the spool when the two
    /// disagree.
    [[nodiscard]] bool firmware_owns_lane_identity() const {
        return traits().firmware_owns_lane_identity;
    }

    /// Our record is the only identity a lane has, so "Keep Spool Info on Eject" is offered and
    /// decides whether an empty lane keeps it.
    [[nodiscard]] virtual bool lane_record_is_only_identity() const {
        return false;
    }

    /// The lane emptied: its record's `loaded` turns false, and its identity goes unless @p
    /// keep_identity. With lane_record_is_only_identity().
    virtual void lane_emptied(int slot_index, bool keep_identity) {
        (void)slot_index;
        (void)keep_identity;
    }

    /// The registry spools this backend took off its lanes since the last call (ejected, ran out,
    /// replaced), by lane: no edit says those left.
    [[nodiscard]] std::map<int, int> take_dropped_local_links() {
        std::lock_guard<std::mutex> lock(dropped_local_links_mutex_);
        return std::exchange(dropped_local_links_, {});
    }

  protected:
    /// Keep for take_dropped_local_links() that the slot held registry spool @p spool_id. Safe
    /// under mutex_.
    void note_dropped_local_link(int slot_index, int spool_id) {
        std::lock_guard<std::mutex> lock(dropped_local_links_mutex_);
        dropped_local_links_[slot_index] = spool_id;
    }

    /// Send this backend's mapping command. From outside, set_tool_mapping() records the choice
    /// too.
    virtual AmsError set_tool_mapping_impl(int tool_number, int slot_index) = 0;

    /// Lay the lane's resolved identity, presence and weights onto @p slot: the lane's sources
    /// decide what a lane shows. Writes only what a source has stated; tool mapping, temperatures,
    /// errors and the like stay as the backend set them. Call with mutex_ held.
    void apply_resolved_lane(SlotInfo& slot, int slot_index);

  public:
    /// The firmware takes filament out of the extruder after a print, so an empty toolhead at print
    /// start is normal and raises no warning.
    [[nodiscard]] virtual bool auto_unloads_after_print() const {
        return false;
    }

    /// Resume itself feeds filament to the nozzle (Snapmaker U1), so the runout dialog leads with
    /// Resume instead of Load. For the whole backend; IRunoutReload answers for one head.
    [[nodiscard]] bool recovers_filament_on_resume() const {
        return traits().recovers_filament_on_resume;
    }

    /// The units have their own temperature and humidity sensors.
    [[nodiscard]] bool has_environment_sensors() const {
        return traits().has_environment_sensors;
    }

    /// The only materials the firmware accepts, or nullopt when it takes any text. The spool editor
    /// offers only these (helix::printer::type_allowed()).
    [[nodiscard]] virtual std::optional<std::vector<std::string>> get_supported_materials() const {
        return std::nullopt;
    }

    /// Other spellings of those materials, (alias, target) without regard to case, for where the
    /// filament database groups differently than the firmware: "Silk PLA" is PLA there and SILK on
    /// an AD5X IFS.
    [[nodiscard]] virtual std::vector<std::pair<std::string, std::string>>
    get_material_aliases() const {
        return {};
    }

    /// @p material as the firmware accepts it: match_material() over get_supported_materials() and
    /// get_material_aliases(), else the first supported one. Unchanged without a list.
    [[nodiscard]] virtual std::string normalize_material(const std::string& material) const;
    /// normalize_material() against @p supported, for a caller that holds mutex_.
    [[nodiscard]] std::string
    normalize_material_to(const std::string& material,
                          const std::optional<std::vector<std::string>>& supported) const;

    /// The discovery that selected this backend, before start(). Take discovery's facts from here,
    /// not from the global PrinterState, which is not published yet on the first connect.
    virtual void set_discovery(const helix::PrinterDiscovery& discovery) {
        (void)discovery;
    }

    /// For the mock, which answers G-code with response lines.
    virtual void set_gcode_response_callback(std::function<void(const std::string&)>) {}

    // Asked during discovery, before any backend exists

    /// The backend of @p type owns the filament sensor @p bare_name (without its Klipper object
    /// type), by that backend's own owns_filament_sensor(). Names with a system's keyword (mmu_*,
    /// afc_*) are not asked here: sensor_name_names_filament_system().
    static bool sensor_belongs_to_backend(AmsType type, const std::string& bare_name,
                                          const helix::PrinterDiscovery& discovery);

    /// @p lower_name carries the keyword of some filament system ("ercf_gate", "afc_hub"), detected
    /// or not. Each backend's header lists its own (kSensorNameKeywords).
    static bool sensor_name_names_filament_system(std::string_view lower_name);

    /// Where backends keep their lane records when the firmware owns lane_data. A bypass record is
    /// left there once the system is gone, and AmsState does not read it.
    [[nodiscard]] static std::vector<std::string> private_lane_record_namespaces();

    /// Every status object the filament systems in @p hw need, merged from the backends' own
    /// required_status_objects. A value is the field list, or null for the whole object.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    /// The backend for @p detected_type, or nullptr for NONE; the mock when
    /// RuntimeConfig::should_mock_ams(). @p hw tells variants of one type apart; null builds the
    /// base one.
    static std::unique_ptr<AmsBackend> create(AmsType detected_type, IMoonrakerAPI* api,
                                              helix::IMoonrakerClient* client,
                                              const helix::PrinterDiscovery* hw = nullptr);

    /// A mock whatever the printer is.
    static std::unique_ptr<AmsBackend> create_mock(int slot_count = 4);

    /// Load what backends remember across sessions and printers from @p config_dir. Call once,
    /// before any backend is created: one built earlier knows nothing.
    static void init_persistent_state(const std::string& config_dir);

    /// Release what init_persistent_state() loaded, at process exit.
    static void shutdown_persistent_state();

  private:
    /// Innermost: nothing else is locked under it.
    std::mutex dropped_local_links_mutex_;
    std::map<int, int> dropped_local_links_;

    /// Tool -> slot aimed from our UI. tool_mapping_origin() believes an entry only while the live
    /// routing still agrees with it.
    mutable std::mutex authored_mappings_mutex_;
    std::map<int, int> authored_mappings_;
};

/// The user's reason for a refusal, "" for Eligible. In English: callers wrap it with lv_tr().
const char* filament_op_eligibility_reason(AmsBackend::FilamentOpEligibility e);

} // namespace helix
