// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_backend.h
 * @brief Abstract platform-independent interface for multi-filament system operations
 *
 * @pattern Pure virtual interface + static create()/create_auto() factory methods
 * @threading Implementation-dependent; see concrete implementations
 *
 * @see ams_backend_happy_hare.cpp, ams_backend_afc.cpp
 */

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

/**
 * @brief The capability answers a backend gives the same way for its whole life.
 *
 * Each backend declares one `static constexpr BackendTraits kTraits` and returns
 * it from AmsBackend::traits(); the public predicates of the same name read it.
 * Every field is documented at its accessor on AmsBackend. The defaults are what
 * a backend that sets nothing answers. A capability that depends on discovery,
 * configuration that arrives later, or live status is not a trait: it stays a
 * virtual on AmsBackend.
 *
 * AmsBackendMock copies the kTraits of the backend each persona stands in for,
 * so the mock cannot drift from the hardware it emulates.
 */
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
    bool printer_reports_spool_ids = false;
    bool recovers_filament_on_resume = false;
    bool has_environment_sensors = false;
    bool holds_optimistic_action = false;
    bool unloads_stand_alone = false;
    bool raises_runout_fault = false;
    bool raises_runout_fault_during_job = false;
    /// How long, in seconds, a runout pause waits for this backend's own fault
    /// before HelixScreen shows its runout guidance (helix::runout_ownership).
    /// Read only when raises_runout_fault_during_job is set.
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

/**
 * @brief What one head can do with filament, and why not.
 *
 * Answers filament questions only. Whether the head is mounted is never an
 * input: a backend that needs the tool on the carriage to feed it mounts the
 * tool inside the op.
 */
struct HeadFilamentOps {
    FilamentOpSupport load = FilamentOpSupport::Automatic;
    FilamentOpSupport unload = FilamentOpSupport::Automatic;
    std::string load_reason;   ///< Translated; empty when load is Automatic
    std::string unload_reason; ///< Translated; empty when unload is Automatic
    /// A Manual load here is a hand push into the head's own extruder, so the screen
    /// offers the guided manual load (heat, push, prime) in place of the reason.
    bool guided_hand_load = false;
};

/**
 * @brief The entry of @p list that @p material names, or nullopt
 *
 * Case-insensitive exact match, then @p aliases, then the filament database's
 * compat_group (e.g. "Wood PLA" -> "PLA"). No fallback: an unmatched material
 * stays unmatched. AmsBackend::normalize_material() adds its own.
 */
[[nodiscard]] std::optional<std::string>
match_material(const std::string& material, const std::vector<std::string>& list,
               const std::vector<std::pair<std::string, std::string>>& aliases = {});

/**
 * @brief Abstract interface for AMS/MMU backend implementations
 *
 * Provides a platform-agnostic API for multi-filament operations.
 * Concrete implementations handle system-specific details:
 * - AmsBackendHappyHare: Happy Hare MMU via Moonraker
 * - AmsBackendAfc: AFC-Klipper-Add-On via Moonraker
 * - AmsBackendMock: Simulator mode with fake data
 *
 * Design principles:
 * - Hide all backend-specific commands/protocols from AmsManager
 * - Provide async operations with event-based completion
 * - Thread-safe operations where needed
 * - Clean error handling with user-friendly messages
 */
class AmsBackend : public AmsCapabilityHost {
  public:
    virtual ~AmsBackend() = default;

    // Event Types

    /**
     * @brief Standard AMS event types
     *
     * Events are delivered asynchronously via registered callbacks.
     * Event names are strings to allow backend-specific extensions.
     */
    static constexpr const char* EVENT_STATE_CHANGED = "STATE_CHANGED"; ///< System state updated
    static constexpr const char* kEventSlotChanged = "SLOT_CHANGED";    ///< Slot info updated
    static constexpr const char* kEventLoadComplete = "LOAD_COMPLETE";  ///< Load operation finished
    static constexpr const char* kEventUnloadComplete =
        "UNLOAD_COMPLETE";                                           ///< Unload operation finished
    static constexpr const char* kEventToolChanged = "TOOL_CHANGED"; ///< Tool change completed
    static constexpr const char* kEventError = "ERROR";              ///< Error occurred
    /// The firmware answered a load, unload or tool change without ever
    /// starting it: the action never left IDLE before the reply.
    static constexpr const char* kEventOperationIgnored = "OPERATION_IGNORED";
    /// Klipper rejected an Endless Spool switch after it was sent: the switch the
    /// user flipped goes back to what the backend still reports.
    static constexpr const char* kEventEndlessSpoolRefused = "ENDLESS_SPOOL_REFUSED";
    static constexpr const char* kEventAttentionRequired =
        "ATTENTION"; ///< User intervention needed

    // Lifecycle Management

    /**
     * @brief Initialize and start the AMS backend
     *
     * Connects to the underlying AMS system and starts monitoring state.
     * For real backends, this initiates Moonraker subscriptions.
     * For mock backend, this sets up simulated state.
     *
     * @return AmsError with detailed status information
     */
    virtual AmsError start() = 0;

    /**
     * @brief Stop the AMS backend
     *
     * Cleanly shuts down monitoring and releases resources.
     * Safe to call even if not started.
     */
    virtual void stop() = 0;

    /**
     * @brief Release subscriptions without unsubscribing
     *
     * Use during shutdown when the helix::IMoonrakerClient may already be destroyed.
     * This abandons the subscription rather than trying to call into the client.
     * Backends that hold SubscriptionGuards should call release() on them.
     */
    virtual void release_subscriptions() {}

    /**
     * @brief Last word to the printer before the client disconnects
     *
     * Teardown (a printer switch or app exit) calls it on the main thread
     * while the client is still connected, so a backend can end an operation
     * that would otherwise leave the printer holding heaters or a machine
     * state. May block briefly for a reply. Panels and subjects are still
     * alive, so work it triggers may update subjects (an overlay refreshing
     * its state); it must not open or close UI: no modals, no navigation.
     */
    virtual void before_disconnect() {}

    /**
     * @brief Re-fetch authoritative slot/state from the printer.
     *
     * Called from UI sites where the user expects a fresh view of slot state
     * (e.g., entering the filament assignment screen). Lets users self-recover
     * from any drift between cached UI state and printer truth without a
     * full reconnect.
     *
     * Safe to call repeatedly — implementations should debounce/coalesce.
     * Default: no-op. Override in backends with a meaningful resync path.
     */
    virtual void request_resync() {}

    /**
     * @brief Check if backend is currently running/initialized
     * @return true if backend is active and ready for operations
     */
    [[nodiscard]] virtual bool is_running() const = 0;

    /**
     * @brief Where this backend sits in AmsState::backends_
     *
     * Stamped by AmsState::add_backend() when the backend is registered;
     * -1 until then.
     */
    [[nodiscard]] int backend_index() const {
        return backend_index_;
    }

    /**
     * @brief This backend's lane id for one of its own slots
     *
     * Several backends coexist, so a slot index alone names a position on
     * every one of them at once. A backend that registration has not stamped,
     * and a slot index outside this backend's block, both yield
     * helix::ams::kInvalidLaneId, which the lane funnels drop.
     *
     * Public because a caller holding a backend pointer needs the same
     * answer the backend gives itself: deriving the id from anything but the
     * backend an edit was written through puts the record on a lane that edit
     * never touched.
     */
    [[nodiscard]] helix::ams::LaneId lane_id(int slot_index) const {
        return helix::ams::lane_id_for(backend_index_, slot_index);
    }

  private:
    /// Registration stamps this exactly once, from AmsState::add_backend().
    /// A second writer would re-file every later declaration on this backend
    /// onto another backend's block, with nothing to report it.
    friend class AmsState;
    void set_backend_index(int index) {
        backend_index_ = index;
    }

    int backend_index_ = -1;

  public:
    // Event System

    /**
     * @brief Callback type for AMS events
     *
     * @param event_name Event identifier (EVENT_* constants)
     * @param data Event-specific payload (JSON string or empty)
     */
    using EventCallback =
        std::function<void(const std::string& event_name, const std::string& data)>;

    /**
     * @brief Register callback for AMS events
     *
     * Events are delivered asynchronously and may arrive from background threads.
     * The callback should be thread-safe or post to main thread.
     *
     * @param callback Handler function for events
     */
    virtual void set_event_callback(EventCallback callback) = 0;

    // State Queries

    /**
     * @brief Get current AMS system information
     *
     * Returns a snapshot of the current system state including:
     * - System type and version
     * - Current tool/slot selection
     * - All unit and slot information
     * - Capability flags
     *
     * @return Current AmsSystemInfo (copy, safe for caller to hold)
     */
    [[nodiscard]] virtual AmsSystemInfo get_system_info() const = 0;

    /**
     * @brief Re-format status text this backend translated while parsing
     *
     * Runs on the main thread on every language switch, before AmsState
     * re-syncs the backend. A fixed phrase stored as its untranslated catalog
     * key (TR_NOOP) needs nothing here, since AmsState translates
     * operation_detail at display time. Override only for text composed from
     * translated parts ("Lane 2: Load failed") that would otherwise keep the
     * old language until the firmware reports something new.
     */
    virtual void refresh_translated_texts() {}

    /**
     * @brief Get the detected AMS type
     * @return AmsType enum value
     */
    [[nodiscard]] virtual AmsType get_type() const = 0;

    /**
     * @brief The constant capability answers; see BackendTraits.
     *
     * A backend overrides this to return its own `kTraits`. Callers use the
     * named predicates (has_physical_tray(), ...), which read this.
     */
    [[nodiscard]] virtual BackendTraits traits() const {
        return {};
    }

    /**
     * @brief Whether this backend manages the Spoolman active spool itself
     *
     * Some backends (e.g., AFC) call spoolman_set_active_spool on tool
     * load/unload natively. When true, HelixScreen must NOT call
     * server.spoolman.post_spool_id to avoid racing with the backend.
     *
     * @return true if the backend manages active spool tracking
     */
    [[nodiscard]] virtual bool manages_active_spool() const {
        return false;
    }

    /**
     * @brief Whether linking a spool to the loaded lane makes the firmware set
     * Moonraker's active spool itself
     *
     * Asked only where manages_active_spool() is true: a backend that switches
     * the spool on a lane LOAD may never see a link edit as one, and then the
     * app sets it for the user's explicit link of the loaded lane.
     */
    [[nodiscard]] bool sets_active_spool_on_link() const {
        return traits().sets_active_spool_on_link;
    }

    /// A Klipper status field that says which slot is feeding now: the
    /// object, the path inside it, and each value (spelled as
    /// helix::feed_signal_key() spells it) with the slot it names.
    struct FeedSlotSignal {
        std::string object;
        std::vector<std::string> path;
        std::vector<std::pair<std::string, int>> value_slots;
    };

    /**
     * @brief The status fields that say which slot feeds the toolhead now
     *
     * Read by whatever switches the Spoolman active spool at a lane or tool
     * change where this backend does not (manages_active_spool() false): the
     * HelixPrint plugin follows them with no knowledge of the backend. Empty
     * when the backend has no such field, or when the extruder that is
     * printing already says it (each tool its own extruder).
     */
    [[nodiscard]] virtual std::vector<FeedSlotSignal> feed_slot_signals() const {
        return {};
    }

    /**
     * @brief Whether every tool prints through one shared extruder and heater
     *
     * The tools are separate nozzles (separate heads to the UI), but the one
     * heater only ever heats the mounted nozzle, so heater surfaces show one
     * temperature that follows the mounted tool.
     */
    [[nodiscard]] bool heads_share_heater() const {
        return traits().heads_share_heater;
    }

    /**
     * @brief Why the nozzle heater must not be given a target now
     *
     * Non-empty refuses any nozzle target above 0 (e.g. no tool mounted on a
     * shared-heater changer). Empty when heating is allowed.
     */
    [[nodiscard]] virtual std::string nozzle_heat_blocked_reason() const {
        return {};
    }

    /**
     * @brief Toolhead style this backend implies when the printer database has none
     *
     * AUTO means no opinion.
     */
    [[nodiscard]] ToolheadStyle toolhead_style_hint() const {
        return traits().toolhead_style_hint;
    }

    /**
     * @brief Get information about a specific slot
     * @param slot_index Slot index (0 to total_slots-1)
     * @return SlotInfo struct (copy, safe for caller to hold)
     */
    [[nodiscard]] virtual SlotInfo get_slot_info(int slot_index) const = 0;

    /**
     * @brief What the slot's tag reader reported for the spool now in it
     *
     * The tag's own values, kept while a user edit overrides them, so the
     * editor can mark the fields that came from the tag and restore them
     * (helix::ams::reset_to_tag). A backend with no tag reader, a slot with no
     * reading, and an out-of-range slot all answer nullopt. Thread-safe.
     */
    [[nodiscard]] virtual std::optional<helix::ams::TagReading> tag_reading(int slot_index) const {
        (void)slot_index;
        return std::nullopt;
    }

    /**
     * @brief What a Lane Status Surface tag reader reports for the slot's lane
     *
     * The live reading of a `lane_tags <name>` object or `lane_status.tags`
     * (SPEC.md §2.4): whether a tag is on the lane's reader now and the UID
     * last read there. Unlike tag_reading() it carries no decoded contents, only
     * the tag's identity. nullopt when no reader reports the lane, and for a
     * backend whose lanes have no name a reader could report them by.
     * Thread-safe.
     */
    [[nodiscard]] virtual std::optional<helix::lane_tags::LaneTag> lane_tag(int slot_index) const {
        (void)slot_index;
        return std::nullopt;
    }

    /**
     * @brief Whether the firmware keeps @p slot_index's filament record from
     *        the spool's tag and refuses edits to it
     *
     * The tag then states the filament's color and translucency, and an edit
     * to either never reaches the firmware. False for an out-of-range slot.
     * Thread-safe.
     */
    [[nodiscard]] virtual bool tag_owns_filament_record(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /**
     * @brief Per field, whether get_slot_info(slot_index) shows its tag's value
     *
     * Empty whenever tag_reading() is nullopt. Thread-safe.
     */
    [[nodiscard]] helix::ams::TagProvenance tag_provenance(int slot_index) const {
        const std::optional<helix::ams::TagReading> tag = tag_reading(slot_index);
        if (!tag) {
            return {};
        }
        return helix::ams::tag_provenance(*tag, get_slot_info(slot_index));
    }

    /**
     * @brief Get current action/operation status
     * @return Current AmsAction enum value
     */
    [[nodiscard]] virtual AmsAction get_current_action() const = 0;

    /// Whether a tool or lane change is running, whoever started it. The mounted head and its
    /// offsets can be about to change while the last report still names the old ones.
    [[nodiscard]] virtual bool tool_change_running() const {
        return ams_action_is_busy(get_current_action());
    }

    /**
     * @brief Get currently selected tool number
     * @return Tool number (-1 if none, -2 for bypass on Happy Hare)
     */
    [[nodiscard]] virtual int get_current_tool() const = 0;

    /**
     * @brief Get currently selected slot number
     * @return Slot number (-1 if none, -2 for bypass on Happy Hare)
     */
    [[nodiscard]] virtual int get_current_slot() const = 0;

    /**
     * @brief Slot index currently sourced by the given extruder. Backends that model
     * per-extruder attribution (tool-changers with one spool per tool) override to
     * return the tool->slot mapping. Default returns nullopt; callers fall back to
     * aggregate filament_used_mm + current_slot().
     * @param extruder_idx 0-based extruder index (0 = primary, 1 = extruder1, ...)
     */
    [[nodiscard]] virtual std::optional<int> slot_for_extruder(int extruder_idx) const {
        (void)extruder_idx;
        return std::nullopt;
    }

    /**
     * @brief The firmware's DEFAULT tool -> physical head map.
     *
     * What the printer would do with a file if nobody remapped anything at print
     * time. A firmware that routes by a standing table the user edits on the
     * printer (an AFC lane map, a Happy Hare TTG map, a CFS tool table) routes an
     * unremapped print by that table, so the default answers it: a backend with
     * a Native remap route whose printer has stated its table
     * (firmware_reported_tool_mapping()) reports get_tool_mapping(). Every other
     * backend is lane-per-tool: tool N owns lane N, with no upper bound, unless
     * it overrides this with a standing table it dispatches tools by (OpenAMS
     * groups, ACEPRO slot tool numbers).
     *
     * Not every live map is a default: a U1 freezes get_tool_mapping() at 1:1
     * while its real map lives in print_task_config.extruder_map_table, and a
     * per-print map sent before the job is gone once it ends. Override when the
     * hardware disagrees - a bounded-head machine (Snapmaker U1) or one that
     * publishes a table through another surface (FlashForge AD5X IFS).
     *
     * Adding a third shape must touch only the new backend. A constant in shared
     * code instead of this question is what sent every AFC tool above 3 to lane 0.
     *
     * @note Calls get_tool_mapping(), which takes the backend's mutex_ on most
     *       backends: never call this with mutex_ held.
     */
    [[nodiscard]] virtual helix::FirmwareRouting firmware_default_routing() const;

    /**
     * @brief Does the firmware pick each tool's lane itself when the print starts?
     *
     * Then nothing before the print knows which lane a tool prints from, so
     * firmware_default_routing() names none (FirmwareRouting::picked_at_print())
     * and no surface claims one. Default false.
     */
    [[nodiscard]] virtual bool firmware_picks_lanes_at_print() const {
        return false;
    }

    /**
     * @brief printer.print.start parameters that carry this print's tool map.
     *
     * For a firmware that takes the map per print instead of from a table it
     * keeps (helix::print_start::takes_tool_slots()). @p tool_slots is the
     * print's final map, G-code tool -> this backend's 0-based slot index; the
     * backend names each slot the way the firmware numbers it. Default empty:
     * the print starts with its filename alone.
     *
     * @note May take the backend's mutex_: never call with it held.
     */
    [[nodiscard]] virtual helix::PrintStartParams
    print_start_params(const std::map<int, int>& /*tool_slots*/) const {
        return {};
    }

    /**
     * @brief Channel A: backend-specific classification of one gcode-response
     *        line.
     *
     * Called from GcodeErrorRouter::process_line() (gcode_error_router.cpp),
     * before the generic error_classify::classify(), so domain-aware backends
     * can recognize their own error lines and attach accurate severity +
     * recovery actions. Return nullopt to defer to the generic classifier;
     * return an ErrorEvent to short-circuit it.
     *
     * @warning The router applies **no line filtering at all** — every response
     *          line reaches every backend, `!!` or not. Each override must gate
     *          itself. AFC and Happy Hare take only `!!` lines
     *          (helix::is_bang_line); CFS deliberately takes only NON-`!!`
     *          lines, because its give-up messages arrive via respond_info while
     *          its coded faults belong to the generic key8xx path.
     *
     * See docs/devel/FILAMENT_MANAGEMENT.md § "Two error channels" for the
     * per-backend gate and recovery table.
     *
     * @param raw_line  Unmodified gcode-response line to classify
     * @param ctx       Printer state at the time the line arrived
     * @return ErrorEvent if this backend claims the line, nullopt otherwise
     */
    [[nodiscard]] virtual std::optional<helix::ErrorEvent>
    classify_error(const std::string& /*raw_line*/, const helix::ClassifyContext& /*ctx*/) const {
        return std::nullopt;
    }

    /// Channel B: the current actionable fault, derived from backend STATUS
    /// rather than from a console line. Read through AmsState::standing_fault()
    /// by the surfaces that raise a standing fault, and by AmsState to know
    /// how long the fault's cause holds.
    ///
    /// Returns nullopt when there is no actionable error, or when a bespoke
    /// dialog owns the fault.
    ///
    /// The two channels are independent, not alternatives: AFC overrides BOTH
    /// (its `!!` lands before AFC pauses, so the line and the status edge each
    /// catch cases the other misses — #1171). Happy Hare and CFS are channel A
    /// only; AD5X IFS and QIDI are channel B only.
    [[nodiscard]] virtual std::optional<helix::ErrorEvent> current_error() const {
        return std::nullopt;
    }

    /// What the filament system reports as failed right now, for a question
    /// that must rest on a live report (print start). Not current_error(): that
    /// one hands the fault to a dialog, and a backend whose own dialog or
    /// recovery panel owns it answers nullopt there. Nullopt when nothing is
    /// failed at this moment; a backend with no live report of its own keeps
    /// the default. @p tools_used are the print's tools (empty: unknown); a
    /// failure on a head it does not use is not its question.
    [[nodiscard]] virtual std::optional<std::string>
    live_fault_text(const std::set<int>& /*tools_used*/) const {
        return std::nullopt;
    }

    /// The lane (0-based) a fault text names, in the way this filament
    /// system's own messages label lanes; -1 when it names none this backend
    /// can read. AmsState::standing_fault() asks it before letting a cause
    /// text stand above an action bound to one lane
    /// (RecoveryAction::acts_on_lane).
    [[nodiscard]] virtual int lane_named_in(const std::string& /*text*/) const {
        return -1;
    }

  protected:
    /**
     * @brief The recovery buttons this backend offers for its current fault.
     *
     * The companion to classify_error() / current_error(): those decide *that*
     * there is a fault and what to call it, this decides what the user can tap.
     * Split out as its own hook because the action set is derived from live
     * backend state (is the toolhead loaded, which lane is selected) and is
     * therefore the same answer no matter which of the two entry points asked.
     *
     * @warning **The caller must already hold the backend's own mutex_.**
     *          Both existing overrides read mutex-protected state directly and
     *          take no lock of their own, and every call site is inside a
     *          `std::lock_guard<std::mutex> lock(mutex_)` scope in the same
     *          object. The mutexes are plain `std::mutex`, not recursive, so an
     *          override that locks — or a caller that does not — deadlocks.
     *          Overrides must document and preserve this.
     *
     * The base returns an EMPTY vector, and that is deliberate rather than a
     * placeholder: `decide_presentation()` (gcode_error_router.cpp) keys off
     * `recovery_actions.empty()` to choose MODAL vs MODAL_WITH_RECOVER, so any
     * guessed generic default here would silently promote every non-overriding
     * backend's plain error modal into a recovery prompt with buttons that
     * backend never vetted. Empty preserves today's behaviour exactly: a backend
     * offers recovery only by opting in.
     */
    [[nodiscard]] virtual std::vector<helix::RecoveryAction> build_recovery_actions() const {
        return {};
    }

    /// The action a phased backend publishes: while its own assignment says an
    /// operation is running, what the current step projects to; otherwise the
    /// assignment. IDLE, ERROR and PAUSED name no step, so a phase index a
    /// finished operation left behind never makes the machine read busy, and a
    /// fault always shows.
    [[nodiscard]] static AmsAction project_action(AmsAction assigned,
                                                  std::optional<AmsAction> projected) {
        return projected && ams_action_is_busy(assigned) ? *projected : assigned;
    }

  public:
    /// The template id of the heat step. Narrating it means the firmware is
    /// waiting on the nozzle, so AmsState holds the bar there until the nozzle
    /// is hot (AmsState::apply_narration_phase_id()).
    static constexpr const char* kHeatPhaseId = "heat";

    /// One ordered phase in a backend's toolchange narration model.
    struct ToolchangePhase {
        std::string id;    ///< stable key matched from narration, e.g. "brush"
        std::string label; ///< display label (translatable), e.g. "Brush nozzle"
        bool optional;     ///< if true, stays greyed/Pending when never narrated this swap
    };

    /// Declared ordered phase template for a toolchange operation.
    /// Empty (default) => backend has no narration model; the sidebar uses the
    /// AmsAction-driven step list, unless the backend answers IStepOperation.
    [[nodiscard]] virtual std::vector<ToolchangePhase>
    toolchange_phase_template(StepOperationType /*op*/) const {
        return {};
    }

    /**
     * @brief True when the carriage can hold no tool at all, so a current tool
     *        of -1 means "nothing mounted" rather than "nothing loaded".
     *
     * True where heads dock: mounting and parking one is never a filament op.
     */
    [[nodiscard]] bool carriage_can_be_empty() const {
        return traits().carriage_can_be_empty;
    }

    /**
     * @brief True when every tool is a head that never leaves the machine (IDEX,
     *        several hot ends on one carriage): a tool change only makes another
     *        head active.
     *
     * One head is always active, so carriage_can_be_empty() is false there, and
     * no surface offers to pick a tool up or park one. An operation aimed at
     * another head still changes to it first.
     *
     * The active head says nothing about filament, though the backend's
     * is_filament_loaded() follows it so that its spool is the active one, and
     * nothing about the other head being idle: IDEX copy and mirror modes print
     * with both.
     */
    [[nodiscard]] bool heads_are_fixed() const {
        return traits().heads_are_fixed;
    }

    /**
     * @brief True when Load is a firmware feed that cannot tell an inserted strand
     *        from a fed one.
     *
     * A changer whose firmware offers a feed command (see
     * toolchanger_addon::ToolFeed) answers Load with that feed. A head that
     * reads loaded still accepts Load there, and the firmware heats the right
     * head itself.
     */
    [[nodiscard]] bool load_feeds_filament() const {
        return traits().load_feeds_filament;
    }

    /**
     * @brief True when load_filament() itself clears whatever lane is seated in
     *        the target's path before feeding the target.
     *
     * The planner then sends Load even when needs_unload_before_load() answers
     * true, instead of routing the swap through change_tool(). A tool change on
     * a machine whose heads dock only mounts a head, so it cannot stand in for a
     * lane swap there.
     */
    [[nodiscard]] bool load_swaps_seated_lane() const {
        return traits().load_swaps_seated_lane;
    }

    /**
     * @brief Whether load_filament() would refuse this lane right now, and why.
     *
     * The firmware-state refusal a backend makes before it sends a lane load,
     * answered without sending, so plan_load() refuses before any preheat or
     * homing. Success means this side would send the load, not that the
     * printer will accept it.
     */
    [[nodiscard]] virtual AmsError can_load_lane(int /*slot_index*/) const {
        return AmsErrorHelper::success();
    }

    /**
     * @brief Why this slot's unload is unavailable, in one line, or empty.
     *
     * A disabled button with no explanation reads as a bug. This is for the case
     * where the refusal is a real machine state the user can act on, not merely
     * "nothing is loaded" - which the UI already conveys by having nothing to
     * unload. Empty means "no explanation worth showing"; surfaces omit the hint.
     */
    [[nodiscard]] virtual std::string unload_blocked_reason(int /*slot_index*/) const {
        return {};
    }

    /**
     * @brief Why Eject is unavailable for this lane, in one line, or empty.
     *
     * Same contract as unload_blocked_reason(): the refusal is a configuration the
     * user can fix, so the lane menu states it instead of silently omitting the
     * action. Empty means eject is available or there is nothing to say.
     */
    [[nodiscard]] virtual std::string eject_unavailable_reason(int /*slot_index*/) const {
        return {};
    }

    /**
     * @brief True when this backend already populates remaining_weight_g from a live
     * printer-side source. FilamentConsumptionTracker skips slots on such backends
     * to avoid double-counting.
     */
    [[nodiscard]] bool tracks_consumption_natively() const {
        return traits().tracks_consumption_natively;
    }

    /**
     * @brief Check if filament is currently loaded in extruder
     * @return true if filament is loaded
     */
    [[nodiscard]] virtual bool is_filament_loaded() const = 0;

    /**
     * @brief Whether filament sits in the toolhead that this backend cannot
     *        account for (no lane/spool claims it).
     *
     * Print-start gate input: an unaccounted toolhead load at print start
     * usually means leftover filament from a cancelled or aborted operation;
     * the print-start pipeline warns so the user can purge it or accept it.
     * Backends that cannot determine this return std::nullopt ("unknown" —
     * no warning). The base default is "cannot determine".
     *
     * @return true/false when known, std::nullopt when the backend cannot tell
     */
    [[nodiscard]] virtual std::optional<bool> toolhead_filament_unaccounted() const {
        return std::nullopt;
    }

    /**
     * @brief The question to ask before a slotless toolhead unload.
     *
     * Has lanes only when filament sits in the toolhead, the backend cannot name
     * the lane it came from, and its unload command needs one. The caller asks
     * which lane is in the head and passes it to unload_filament(), or passes
     * kClearToolheadSlot for "Not sure" when the question offers it. No lanes
     * means unload_filament(-1) resolves the lane itself.
     */
    [[nodiscard]] virtual UnloadLaneQuestion unload_lane_question() const {
        return {};
    }

    // Filament Path Visualization

    /**
     * @brief Get the path topology for this AMS system
     *
     * Determines how the filament path is rendered:
     * - LINEAR: Selector picks from multiple gates (Happy Hare ERCF)
     * - HUB: Multiple lanes merge through a hub (AFC Box Turtle)
     *
     * @return PathTopology enum value
     */
    [[nodiscard]] virtual PathTopology get_topology() const = 0;

    /**
     * @brief Whether per-lane tubes converge at a combiner on the print head.
     *
     * True for passthrough-selector systems: a linear selector routes each
     * lane's OWN tube (unlike ERCF/Tradrack, whose selector is the
     * convergence), so the merge is delegated to a combiner bolted just
     * above the toolhead and the shared path below it is centimetres. The
     * path canvas composes this with the topology: each lane tube is drawn
     * the full height into a hub box hugging the toolhead, instead of a
     * selector's single output line or a mid-machine merge unit.
     */
    [[nodiscard]] bool hub_on_toolhead() const {
        return traits().hub_on_toolhead;
    }

    /**
     * @brief Get the path topology for a specific unit
     *
     * In mixed-topology systems (e.g., Box Turtle + OpenAMS), different units
     * may have different topologies. This method returns the topology for a
     * specific unit by index.
     *
     * Default implementation falls back to get_topology() for backward compat.
     *
     * @param unit_index Index of the unit (0-based)
     * @return PathTopology for this unit, or system-wide topology if unknown
     */
    [[nodiscard]] virtual PathTopology get_unit_topology(int unit_index) const {
        (void)unit_index;
        return get_topology();
    }

    /**
     * @brief Get current filament position in the path
     *
     * Returns which segment the filament is currently at/in.
     * Used for highlighting the active portion of the path visualization.
     *
     * @return PathSegment enum value (NONE if no filament in system)
     */
    [[nodiscard]] virtual PathSegment get_filament_segment() const = 0;

    /**
     * @brief Get filament position for a specific slot
     *
     * Returns how far filament from a specific slot extends into the path.
     * Used for visualizing all installed filaments, not just the active one.
     * For non-active slots, this typically shows filament up to the prep sensor.
     *
     * @param slot_index Slot index (0 to total_slots-1)
     * @return PathSegment enum value (NONE if no filament installed at slot)
     */
    [[nodiscard]] virtual PathSegment get_slot_filament_segment(int slot_index) const = 0;

    /**
     * @brief LIVE: filament present at this slot's toolhead/extruder.
     *
     * Reports the per-slot toolhead/motion-switch sensor state (e.g. the
     * Snapmaker per-tool `filament_motion_sensor`). This is the real-time signal
     * the panel observes to redraw the path the instant filament reaches (or
     * leaves) a slot's toolhead.
     *
     * Default false = "no per-slot toolhead sensor"; the panel falls back to the
     * slot's path segment / status. Backends override ONLY where the signal
     * genuinely exists in their parse — never fabricate.
     *
     * @param slot_index Slot index (0 to total_slots-1)
     * @return true if filament is detected at this slot's toolhead
     */
    [[nodiscard]] virtual bool slot_has_filament_at_toolhead(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /**
     * @brief Whether this backend's parse carries per-slot loaded truth.
     *
     * Answers "does get_slot_info(i).status carry the seated answer for slot
     * i?" — either because the firmware publishes it per slot (AFC's
     * tool_loaded) or because the parse derives it there on every frame (CFS,
     * from the T{n}.filament letter plus the toolhead switch). Backends that
     * answer true have their per-slot status believed over the aggregate pair;
     * see slot_is_actively_loaded().
     *
     * Default false, and deliberately so. A backend that never marks the active
     * slot LOADED would report every slot unloaded and blank the active-lane
     * highlight — worse than the aggregate staleness this seam exists to fix.
     * Opt in only once the backend's parse genuinely sets SlotStatus::LOADED on
     * the seated slot, and cover it with a test that fails if the parse stops
     * doing so.
     *
     * Staying false is a legitimate answer, not a gap. Happy Hare's mmu.gate /
     * mmu.filament and Toolchanger's toolchanger.tool_number are firmware's own
     * single-valued statements, parsed verbatim into the aggregate pair; their
     * per-slot stamps are derived FROM it, so believing those back would only add
     * staleness. Toolchanger has no filament signal of any kind for a per-slot
     * rule to be authoritative about. See docs/devel/FILAMENT_MANAGEMENT.md
     * § "Per-Slot Load Authority".
     *
     * @return true if get_slot_info(i).status is authoritative for "loaded"
     */
    [[nodiscard]] bool has_per_slot_loaded_authority() const {
        return traits().has_per_slot_loaded_authority;
    }

    /**
     * @brief Why Clear Spool is not this app's to do on @p slot_index, or empty
     *
     * A backend whose spool link another program owns names that program
     * here; the menu greys Clear with the reason and the dispatch refuses it.
     */
    [[nodiscard]] virtual std::string clear_spool_refusal(int /*slot_index*/) const {
        return {};
    }

    /**
     * @brief Firmware "seated & loaded" for this slot.
     *
     * The single source of truth for the active-lane highlight, replacing the
     * divergent badge/top-right reads, and (with
     * slot_has_filament_at_toolhead()) the gate on the Load/Unload affordances.
     *
     * Two rules, selected by has_per_slot_loaded_authority():
     *
     *  - Per-slot backends read the slot's own LOADED status. This is the
     *    truthful answer to a per-slot question and cannot disagree with itself
     *    across slots.
     *  - Everyone else derives it from the aggregate current_slot +
     *    filament_loaded pair. That derivation is only as good as our tracking
     *    of the active-slot pointer: when it names the wrong slot, or lags a
     *    toolchange, every affordance built on this predicate inherits the wrong
     *    answer (#1194 — Load stayed enabled on a lane AFC had already seated).
     *
     * Backends may still override outright where neither rule fits.
     *
     * @param slot_index Slot index (0 to total_slots-1)
     * @return true if firmware considers this slot seated and loaded
     */
    [[nodiscard]] virtual bool slot_is_actively_loaded(int slot_index) const {
        if (has_per_slot_loaded_authority()) {
            return get_slot_info(slot_index).status == SlotStatus::LOADED;
        }
        return slot_index == get_current_slot() && is_filament_loaded();
    }

    /**
     * @brief Filament sits in this slot's toolhead but short of the nozzle.
     *
     * Not loaded, so Load stays offered, yet a heated unload still has filament
     * to act on, so Unload and Purge are offered too. Every Unload gate ORs this
     * onto its own loaded answer; no Load gate reads it.
     *
     * Default false: only a backend with a per-toolhead presence switch that
     * reads independently of the load state can answer it, or one whose unload
     * reaches a head that is not seated (a tool changer that mounts to feed).
     */
    [[nodiscard]] virtual bool slot_filament_parked_in_toolhead(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /**
     * @brief Infer which segment has an error
     *
     * When an error occurs, this determines which segment of the path
     * is most likely the problem area based on sensor states and
     * current operation. Used for visual error highlighting.
     *
     * @return PathSegment enum value (NONE if no error or can't determine)
     */
    [[nodiscard]] virtual PathSegment infer_error_segment() const = 0;

    /**
     * @brief Check if a specific slot has a prep/pre-gate sensor
     *
     * Returns whether the given slot has a prep sensor that can detect
     * filament presence. Used by the path canvas to decide whether to
     * draw a prep sensor dot for each slot.
     *
     * Default implementation returns false (no prep sensor).
     *
     * @param slot_index Slot index (0 to total_slots-1)
     * @return true if slot has a prep/pre-gate sensor
     */
    [[nodiscard]] virtual bool slot_has_prep_sensor(int slot_index) const {
        (void)slot_index;
        return false;
    }

    /**
     * @brief Check if a slot has its own load sensor, between its prep sensor
     *        and the hub (AFC's per-lane `load`)
     *
     * A filament_segment of LANE on such a slot is that sensor's reading. The
     * path canvas draws a band for it only where this answers true.
     *
     * Default implementation returns false (no load sensor).
     */
    [[nodiscard]] virtual bool slot_has_load_sensor(int slot_index) const {
        (void)slot_index;
        return false;
    }

    // Filament Operations

    /**
     * @brief Does this backend's load/unload/tool-change macro home the toolhead
     *        by itself, inside firmware, where HelixScreen cannot see the G28?
     *
     * Decides whether a toolhead-motion filament op is refused during a PAUSED
     * print (see AmsSubscriptionBackend::refuse_if_printing). PRINTING is refused
     * for every backend regardless of this answer.
     *
     * Pausing to swap filament is the runout / colour-change recovery workflow,
     * not an edge case: Klipper's runout handler pauses and tells the user to
     * load filament and press RESUME, and `pause_resume` saves the gcode state so
     * the job resumes from where it left off. Mainsail offers unload on a paused
     * print and it works. AFC goes further — its own `is_printing()` is
     * `print_stats.state == "printing"` (paused is NOT printing, so AFC's
     * firmware guards permit the op), and AFC_PAUSE Z-hops the nozzle clear of
     * the part before handing off to the user's PAUSE macro
     * (AFC-Klipper-Add-On `extras/AFC_error.py` cmd_AFC_PAUSE).
     *
     * What is NOT safe is a firmware macro that buries its own home. On
     * loadcell-Z printers a G28 probes the nozzle DOWN into the bed; issued while
     * a job owns the toolhead that is a collision, and on AD5X/ZMOD it trips
     * ZCONTROL_AUTO into a Klipper shutdown needing a firmware restart to recover.
     *
     * HelixScreen's OWN homing is already handled without this flag, in two
     * layers that both remain in force:
     *   - Layer 1: helix::api::reject_homing_during_active_print() refuses any
     *     app-emitted G28 while PRINTING or PAUSED, in IMoonrakerAPI::execute_gcode
     *     and MoonrakerMotionAPI::execute_gcode.
     *   - AmsSubscriptionBackend::ensure_homed_then() only emits G28 when
     *     toolhead.homed_axes lacks "xyz" — and a paused print is homed by
     *     construction, so it emits nothing.
     * This flag therefore covers exactly one thing: homes Layer 1 cannot see.
     *
     * Default: false. Override true ONLY with positive evidence that the specific
     * firmware macro this backend dispatches homes on its own; "not sure" must
     * stay false, because a permanent false refusal is its own broken workflow
     * (bundle JX2FVRB9).
     *
     * Distinct from delegates_homing_to_printer() (load/unload homing
     * delegation); the two must stay separate.
     */
    [[nodiscard]] bool filament_ops_self_home() const {
        return traits().filament_ops_self_home;
    }

    /**
     * @brief Does this backend's load or unload mount a docked head by itself?
     *
     * A load or unload of a docked head fetches that head first (the
     * WonderMaker ZR with its head-mounting LOAD_FILAMENT / UNLOAD_FILAMENT), so
     * on a PAUSED print the op hides a tool change and is refused like a
     * self-homing one (paused_refuses_filament_ops()). Nothing homes, so a plain
     * tool change is not refused: it answers to filament_ops_self_home() alone
     * and gets the paused-swap confirmation.
     *
     * Default: false.
     */
    [[nodiscard]] bool filament_ops_mount_head() const {
        return traits().filament_ops_mount_head;
    }

    /**
     * @brief Does a PAUSED print refuse this backend's toolhead-motion filament ops?
     *
     * filament_ops_self_home() or filament_ops_mount_head(). Load, unload, purge
     * and the other toolhead-motion ops read this. A tool change reads
     * filament_ops_self_home() alone (tool_change_print_refusal(),
     * AmsSubscriptionBackend::refuse_tool_change_if_printing()).
     */
    [[nodiscard]] bool paused_refuses_filament_ops() const {
        return filament_ops_self_home() || filament_ops_mount_head();
    }

    /**
     * @brief Is the home buried in this backend's LOAD macro skipped on a
     *        toolhead that already reports "xyz" homed?
     *
     * Meaningful only where filament_ops_self_home() is true. True means the
     * firmware's load homes conditionally (zMod's `_G28` is
     * `{% if "xyz" not in printer.toolhead.homed_axes %} _HOME {% endif %}`), so
     * a paused, homed job can load without a home reaching the part:
     * print_blocks_filament_load() is the rule that reads it.
     *
     * Default: false. Answer true only with the macro source in hand; an
     * unconditional home answering true drives the nozzle into the print.
     */
    [[nodiscard]] virtual bool self_home_skipped_when_homed() const {
        return false;
    }

    /**
     * @brief Would a load dispatched now first unload filament already at the
     *        toolhead?
     *
     * True for firmware whose load macro clears whatever sits in the head
     * before feeding the target. print_blocks_filament_load() then treats the
     * load as the unload it begins with, so a paused job refuses it wherever
     * it refuses an unload.
     *
     * Default: false. Live state, so it is a virtual and not a trait.
     */
    [[nodiscard]] virtual bool load_unloads_toolhead_now() const {
        return false;
    }

    /**
     * @brief Does the printer-side system arrange its own homing for filament
     *        load/unload ops, so HelixScreen should not send G28 first?
     *
     * AFC answers true when [AFC] auto_home is set in AFC.cfg: its macros
     * home-if-needed themselves, so the G28 that ensure_homed_then() would
     * synthesize is redundant.
     *
     * False-until-config-loaded by construction: the AFC override reads
     * afc_config_, which lands asynchronously, so an early or failed load
     * answers false — at worst one redundant G28, never a skipped home.
     *
     * NOT the same question as filament_ops_self_home() (which gates
     * PAUSED-print refusal); the two must stay separate.
     */
    [[nodiscard]] virtual bool delegates_homing_to_printer() const {
        return false;
    }

    /**
     * @brief Whether the UI should redirect to the AMS panel for slot selection
     *        before loading filament.
     *
     * When true, the filament panel navigates to the AMS management UI so the
     * user can pick a specific slot. When false, the UI falls through to the
     * standard LOAD_FILAMENT macro or raw G-code (e.g. bypass mode where the
     * user is feeding filament directly).
     *
     * Default: true (most backends need slot selection). Override in backends
     * where bypass or other modes allow loading without slot selection.
     */
    [[nodiscard]] virtual bool requires_slot_selection_for_load() const {
        return !is_bypass_active();
    }

    /**
     * @brief Whether a load operation must first unload/cut the currently
     *        present filament (load-vs-swap decision).
     *
     * Returns true when filament is physically at the nozzle (or, for most
     * backends, when a slot is otherwise reported as engaged) so the caller
     * picks the cut-before-load (swap) path instead of a fresh load. Centralized
     * here so the UI and backends agree on the rule and per-variant quirks
     * (e.g. K1 CFS preloads current_slot with an empty nozzle) live in one place.
     *
     * Default: filament at nozzle OR a slot engaged. Override where the
     * current_slot signal does not imply filament at the nozzle.
     *
     * A slot on an independent path is answered false outright — see
     * slot_has_independent_path(). The default rule encodes a SERIAL premise
     * (one shared route to the nozzle, so clear it before another lane can feed)
     * and a lane whose toolhead owns its own extruder shares nothing to clear.
     * Loading tool 3 never requires unloading tool 1.
     *
     * That is not academic on either uniformly-PARALLEL backend, because both
     * report current_slot from the mounted tool and so answered true permanently:
     *   - Snapmaker: routed Load through change_tool() -> `T{n}`, which seats the
     *     carriage and feeds nothing. load_filament() names that as its first
     *     wrong answer; AUTO_FEEDING already targets any extruder directly.
     *   - Toolchanger: the swap arm dispatches change_tool(mapped_tool), but
     *     change_tool() validates its argument as a SLOT and names that slot's
     *     physical tool, bypassing ASSIGN_TOOL remapping — so a remapped tool
     *     number would mount the wrong physical toolhead.
     * This is the PARALLEL-appropriate rule deferred in #1199.
     *
     * @param info        Backend system info snapshot.
     * @param target_slot Global index of the slot the user asked to load. Pass
     *                    -1 when no slot is resolved; the per-lane refinement is
     *                    skipped and the backend-wide topology answers.
     */
    [[nodiscard]] virtual bool needs_unload_before_load(const AmsSystemInfo& info,
                                                        int target_slot) const {
        if (slot_has_independent_path(info, target_slot)) {
            return false;
        }
        return info.filament_loaded || info.current_slot >= 0;
    }

    /**
     * @brief Does @p target_slot reach a nozzle by a route it shares with no
     *        other lane?
     *
     * The question load-vs-swap actually turns on, and it is per-LANE, not
     * per-backend. PathTopology::MIXED exists for exactly this: a unit with some
     * lanes wired straight to their own extruder and others merged through a hub
     * into a shared one. On such a unit the answer differs between two lanes of
     * the same unit, so no backend-wide constant can express it.
     *
     * Three sources, most specific first:
     *   1. AmsUnit::lane_is_hub_routed — AFC's per-lane `hub` field ("direct" /
     *      "direct_load" vs a hub name). Consulted ONLY on a MIXED unit: the
     *      vector stores `false` for lanes whose routing has not been parsed yet
     *      (ams_backend_afc.cpp, #1229 defect 4), and on a uniform unit that
     *      unknown would masquerade as "direct" and skip a swap the machine
     *      needs. On a MIXED unit an out-of-range or unknown lane answers false
     *      (shared), which is the conservative direction.
     *   2. get_unit_topology(position) — the backend's own per-unit answer. Its
     *      default falls back to get_topology(), so backends that never populate
     *      AmsUnit::topology (ToolChanger) still answer correctly.
     *   3. get_topology() — when no unit covers @p target_slot at all, including
     *      target_slot < 0.
     *
     * @warning Reaches a virtual accessor that may take the backend's own mutex
     *          (AmsBackendAfc::get_unit_topology does). Do not call it, or
     *          needs_unload_before_load(), while holding that mutex.
     *          AmsBackendCfs::change_tool() is the one backend-internal caller
     *          and is safe: CFS does not override get_unit_topology(), and its
     *          get_topology() is an inline constant.
     */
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

    // Filament Operations
    //
    // Every real backend derives from AmsSubscriptionBackend, which implements
    // these four as a non-virtual interface: it marks them `final`, runs the
    // print-active gate, and dispatches to a protected do_* hook the backend
    // writes instead. So a subscription backend does not implement these
    // directly and cannot skip the gate. Only AmsBackendMock, which has no
    // IMoonrakerAPI and therefore no print state to consult, overrides them here.

    /**
     * @brief Load filament from specified slot (async)
     *
     * Initiates filament load from the specified slot to the extruder.
     * Results delivered via kEventLoadComplete or kEventError.
     *
     * Requires:
     * - System not busy with another operation
     * - Slot has filament available
     * - Extruder at appropriate temperature
     *
     * @param slot_index Slot to load from (0-based)
     * @return AmsError indicating if operation was started successfully
     */
    virtual AmsError load_filament(int slot_index) = 0;

    /// Load @p slot_index as load_filament() does, measuring the heat the filament
    /// takes from the nozzle on the way. Offered where supports_measured_load().
    virtual AmsError load_filament_measured(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::not_supported("Measured load");
    }

    /// @return true if load_filament_measured() is implemented on this printer
    [[nodiscard]] virtual bool supports_measured_load() const {
        return false;
    }

    /**
     * @brief Unload filament from a specific slot (async)
     *
     * Initiates filament unload from extruder back to its slot.
     * Results delivered via kEventUnloadComplete or kEventError.
     *
     * @param slot_index Slot to unload. MUST be explicit — there is no default.
     *        Callers that mean "whatever is active" should call
     *        unload_active_filament() instead, which resolves current_slot once
     *        (single source of truth) and forwards here. Backends may still
     *        receive slot_index < 0 via that path when current_slot is unknown
     *        (no active tool); each backend's override documents its -1 behavior.
     *
     * Requires:
     * - Filament currently loaded
     * - System not busy with another operation
     * - Extruder at appropriate temperature
     *
     * @return AmsError indicating if operation was started successfully
     */
    virtual AmsError unload_filament(int slot_index) = 0;

    // Batch Filament Operations (parallel-toolhead printers)

    // Heads (backend-neutral filament questions)
    //
    // A head is a nozzle filament is fed into. None of these read the current
    // tool or slot: which head is mounted or active is never an input to a
    // filament op.

    /// How many heads filament can be fed into. One on a shared toolhead.
    [[nodiscard]] virtual int filament_head_count() const {
        return 1;
    }

    /// The head @p slot feeds, or nullopt when it feeds none (a negative slot,
    /// or a source not routed to any head). @p slot is one the caller read
    /// from this backend; the one-head default does not re-read the slot count.
    [[nodiscard]] virtual std::optional<int> head_for_slot(int slot) const {
        if (slot < 0) {
            return std::nullopt;
        }
        return 0;
    }

    /// Whether @p head's load and unload are automatic, manual or unavailable,
    /// with the reason for anything but automatic.
    [[nodiscard]] virtual HeadFilamentOps head_filament_ops(int head) const;

    /// Whether @p head holds filament that an unload would act on. nullopt when
    /// nothing on this machine can tell. Never "is the head mounted".
    [[nodiscard]] virtual std::optional<bool> head_has_filament(int head) const {
        if (head != 0) {
            return std::nullopt;
        }
        return is_filament_loaded();
    }

    /// How many heads one load or unload may name. A backend that answers more
    /// than one implements load_filament_batch() / unload_filament_batch(),
    /// which run them together.
    [[nodiscard]] virtual int max_heads_per_filament_op() const {
        return 1;
    }

    /// The slot @p head is fed from: its Assigned Tool slot, the lane whose
    /// mapped tool is @p head and which feeds that head. nullopt when no slot
    /// is assigned to it. @p info is the caller's get_system_info() reading, so
    /// a caller that already holds one costs the backend no second read.
    [[nodiscard]] virtual std::optional<int> head_source_slot(int head,
                                                              const AmsSystemInfo& info) const;

    /**
     * @brief Whether a batch this process dispatched is still unverified
     *
     * Connect-time cleanup asks this to tell its own live batch from an
     * interlock stranded by an earlier session; true means cleanup must
     * leave the interlock alone.
     */
    [[nodiscard]] virtual bool filament_batch_in_flight() const {
        return false;
    }

    /**
     * @brief Load filament on several slots as ONE operation (async)
     *
     * For parallel-toolhead printers whose firmware serializes per-extruder
     * feed commands itself, so the whole batch is a single gcode script and no
     * client-side sequencer is needed. On AmsSubscriptionBackend backends the
     * batch rides the same gate as the per-slot ops: one in-flight claim
     * covers the whole batch, and the print-active refusal applies.
     *
     * Default: not supported.
     *
     * @param slots Slot indices to load (0-based, order preserved)
     * @return AmsError indicating if the operation was started successfully
     */
    virtual AmsError load_filament_batch(const std::vector<int>& slots) {
        (void)slots;
        return AmsErrorHelper::not_supported("Batch filament load");
    }

    /**
     * @brief Unload filament from several slots as ONE operation (async)
     *
     * Same contract as load_filament_batch(), unload direction.
     *
     * @param slots Slot indices to unload (0-based, order preserved)
     * @return AmsError indicating if the operation was started successfully
     */
    virtual AmsError unload_filament_batch(const std::vector<int>& slots) {
        (void)slots;
        return AmsErrorHelper::not_supported("Batch filament unload");
    }

    /// Why a slot cannot take a filament operation right now. Direction
    /// matters: a lane can be eligible for unload and not for load in the
    /// same instant.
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

    /**
     * @brief Classify whether a slot can take a filament operation
     *
     * Backends that can see per-lane state answer from it; the default stays
     * permissive so backends without that visibility keep ungated behaviour.
     *
     * @param slot_index Slot to ask about (0-based)
     * @param load true for the load direction, false for unload
     * @return a classification; callers render it via
     *         filament_op_eligibility_reason()
     */
    [[nodiscard]] virtual FilamentOpEligibility slot_op_eligibility(int slot_index,
                                                                    bool load) const {
        (void)slot_index;
        (void)load;
        return FilamentOpEligibility::Eligible;
    }

    /**
     * @brief Unload whichever slot the backend currently considers active.
     *
     * Convenience that resolves the active slot from system_info_.current_slot
     * ONCE in the base class and forwards to unload_filament(int). Single
     * source of truth for the "unload active" semantic, so no unload_filament
     * override carries its own "if (slot_index < 0) slot = current_slot" fallback.
     *
     * A per-backend fallback lets a callsite's snapshot of current_slot (read
     * for a "is anything loaded?" guard) diverge from the backend's re-read
     * inside unload_filament, and the stale read can win over the UI's fresh
     * one (the U1 Filament panel would send EXTRUDER=0, the wrong tool).
     *
     * If current_slot is -1 (no active slot known), -1 is forwarded to the
     * backend override, which keeps its own per-backend "trust the firmware"
     * behavior (Snapmaker: bare INNER_FILAMENT_UNLOAD, Toolchanger: not_loaded
     * error, AFC: bare TOOL_UNLOAD, etc).
     */
    AmsError unload_active_filament();

    /**
     * @brief Select tool/slot without loading (async)
     *
     * Moves the selector to the specified slot without loading filament.
     * Used for preparation or manual operations.
     *
     * @param slot_index Slot to select (0-based)
     * @return AmsError indicating if operation was started successfully
     */
    virtual AmsError select_slot(int slot_index) = 0;

    /**
     * @brief Perform tool change (async)
     *
     * Complete tool change sequence: unload current, load new.
     * Equivalent to sending T{tool_number} command.
     * Results delivered via kEventToolChanged or kEventError.
     *
     * @param tool_number Tool to change to (0-based)
     * @return AmsError indicating if operation was started successfully
     */
    virtual AmsError change_tool(int tool_number) = 0;

    /**
     * @brief The G-code a generated print sends to put tool @p tool's head on
     *        the carriage, moving no filament.
     *
     * T<n> where a tool number selects a head. A backend whose T<n> also loads
     * a lane answers with its head-only command. Empty where no command can.
     */
    [[nodiscard]] virtual std::string head_select_gcode(int tool) const {
        return tool < 0 ? std::string() : "T" + std::to_string(tool); // DISPLAY_NUMBERING_OK: gcode
    }

    // Recovery Operations

    /**
     * @brief Attempt recovery from error state
     *
     * Initiates system recovery procedure appropriate to current error.
     * For Happy Hare, this typically invokes MMU_RECOVER.
     *
     * @return AmsError indicating if recovery was started
     */
    virtual AmsError recover() = 0;

    /**
     * @brief Reset the AMS system (async)
     *
     * Resets the system to a known good state.
     * - Happy Hare: Calls MMU_HOME to home the selector
     * - AFC: Calls AFC_RESET to reset the system
     *
     * @return AmsError indicating if operation was started
     */
    virtual AmsError reset() = 0;

    /**
     * @brief Does reset() move filament, rather than only clearing state?
     *
     * The sidebar's Reset button is shared by every backend, but what it
     * dispatches is not: on most it is a state-only fault clear (CFS
     * BOX_ERROR_CLEAR, AFC's lane-picker prompt, QIDI/Snapmaker no-ops) that a
     * user reaches for *during* a job and must stay live. Happy Hare's
     * MMU_HOME is the outlier — it runs an unload sequence before homing the
     * selector — so only there does a running print have to grey the button.
     *
     * Default: false. Override true ONLY with positive evidence that this
     * backend's reset G-code moves filament; a wrong true deletes the recovery
     * path exactly when the user needs it.
     *
     * Distinct from filament_ops_self_home(), which asks whether a load/unload
     * macro homes the printer's own toolhead.
     */
    [[nodiscard]] bool reset_moves_filament() const {
        return traits().reset_moves_filament;
    }

    /**
     * @brief Whether the sidebar's Reset button means anything here.
     *
     * False where the backend has no state for a reset to clear that its own
     * recovery does not already cover: a tool changer, whose reset re-runs its
     * initialisation, and the Snapmaker U1, whose reset is a no-op.
     */
    [[nodiscard]] bool supports_reset() const {
        return traits().supports_reset;
    }

    /**
     * @brief Whether reset() has a command to send on this machine.
     *
     * A runtime answer, unlike supports_reset(): one backend can drive machines
     * where the command exists and machines where it does not. The device
     * operations overlay's Home button and the sidebar's Reset button follow it.
     */
    [[nodiscard]] virtual bool reset_available() const {
        return true;
    }

    /// Whether recover() has a command to send on this machine. The device
    /// operations overlay's Recover button follows it.
    [[nodiscard]] virtual bool recover_available() const {
        return true;
    }

    /**
     * @brief Clear a latched fault so the system stops reporting an error
     *
     * Bookkeeping only — this never moves filament. Distinct from
     * recover_lane_position(), which is a physical retract.
     *
     * Scope is backend-defined. AFC has no per-lane fault clear, so it ignores
     * slot_index and clears system-wide (RESET_FAILURE + AFC_CLEAR_MESSAGE).
     * Happy Hare clears per-gate (MMU_RECOVER GATE=n). Callers always pass the
     * slot they mean and let the backend decide what it can honour.
     *
     * Must be safe to call from IDLE: a latched fault routinely outlives the
     * operation that produced it, which is precisely when clearing matters.
     * It is also called mid-print (the sidebar's Reset, dismissing a filament
     * error), so it never sends an operation cancel: on some firmware that
     * cancel is CANCEL_PRINT or an unload.
     *
     * The default has no fault to clear and succeeds without sending anything.
     *
     * @param slot_index Slot the user acted on, or -1 for "no particular slot"
     * @return AmsError indicating if the operation was started
     */
    virtual AmsError clear_fault(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::success();
    }

    /// True when reset() retires a latched fault itself and its command also
    /// does what clear_fault()'s would, so a caller about to reset skips the
    /// clear rather than sending the same release twice.
    [[nodiscard]] virtual bool reset_retires_fault() const {
        return false;
    }

    /// @return true if recover_with_state() is implemented
    [[nodiscard]] bool supports_recover_with_state() const {
        return traits().supports_recover_with_state;
    }

    /**
     * @brief Eject filament from a specific lane (async)
     *
     * Reverses the lane's extruder motor to release filament so the spool
     * can be physically removed. Different from unload_filament() which
     * retracts filament from the toolhead back through the hub.
     *
     * For AFC: sends LANE_UNLOAD LANE={name}
     * Default implementation returns NOT_SUPPORTED.
     *
     * @param slot_index Lane to eject from (0-based)
     * @return AmsError indicating if operation was started
     */
    virtual AmsError eject_lane(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::not_supported("Lane eject not supported");
    }

    /**
     * @brief Check if per-lane eject is supported
     * @return true if eject_lane() is implemented
     */
    [[nodiscard]] virtual bool supports_lane_eject() const {
        return false;
    }

    /// @return true if preload_lane() is implemented
    [[nodiscard]] bool supports_lane_preload() const {
        return traits().supports_lane_preload;
    }

    /**
     * @brief Check if eject_lane() works even when the lane reports EMPTY/runout
     *
     * True if eject_lane() works even when the lane reports EMPTY/runout — i.e. a
     * cold retract that ignores the presence sensor, used to recover a snapped
     * chunk stuck in an idle lane. Distinct from supports_lane_eject() (eject an
     * idle lane that still has filament present).
     *
     * @return true if a cold, sensor-ignoring eject is available
     */
    [[nodiscard]] bool supports_force_eject() const {
        return traits().supports_force_eject;
    }

    /**
     * @brief Whether eject_lane() on the loaded lane unloads it first, then ejects
     *
     * The loaded lane's menu then offers Eject beside Unload, so pulling the
     * spool out does not need the printer's own console.
     */
    [[nodiscard]] bool ejects_loaded_lane() const {
        return traits().ejects_loaded_lane;
    }

    /**
     * @brief Whether this backend's COLD lane ops are themselves refused mid-print
     *
     * The cold lane ops (Eject / Recover / ForceEject) move no toolhead, so the
     * shared affordance rule deliberately exempts them from the print gate that
     * blocks a heated unload — see OpButtonState::unload_is_cold_lane_op. That
     * exemption is about OUR gate. It says nothing about whether the firmware on
     * the other end will accept the command.
     *
     * AFC does not: `cmd_LANE_UNLOAD` opens with
     * `if self.function.is_printing(): AFC_error(...); return`. A backend that
     * answers true here keeps its cold ops greyed while the print gate is
     * closed, so the button is not offered into a guaranteed refusal.
     *
     * This survived the removal of eject_lane()'s condition mirror
     * (prestonbrown/helixscreen#1258) because it is a different kind of claim: a
     * single predicate that has been the first line of that macro at every AFC
     * version checked, rather than a transcription of the version-dependent
     * if/elif chain below it. Re-verify it against the AFC checkout rather than
     * trusting this comment. Note the refusal it avoids is the one AFC DOES
     * report (AFC_error reaches message_queue and so AFC.message), so if this
     * ever goes stale the symptom is a toast, not silence.
     *
     * Default false: for every other backend the exemption is correct, and the
     * cold ops stay reachable mid-pause for clearing a snapped strand.
     *
     * @return true if a print blocks this backend's cold lane ops too
     */
    [[nodiscard]] bool cold_lane_ops_refused_during_print() const {
        return traits().cold_lane_ops_refused_during_print;
    }

    /**
     * @brief Whether the slot can be unloaded from the toolhead.
     *
     * Gates the context-menu "Unload" action, and (inverted) also suppresses the
     * "Load" action for the same slot: a slot the firmware still considers
     * seated/active should not offer Load.
     *
     * The default rule is topology-aware so every backend behaves consistently
     * without per-backend duplication:
     *
     *  - PARALLEL toolchangers give each tool its own independent toolhead, so
     *    any tool that currently holds filament is independently unloadable. We
     *    key on is_present() — the same presence signal the menu's Load button
     *    uses — so Load and Unload always agree.
     *  - Selector / hub MMUs (Happy Hare, AFC, ACE, CFS, AD5X, QIDI) share one
     *    extruder, so only the slot actually seated at the toolhead (LOADED) can
     *    be unloaded.
     *
     * Note that BOTH PARALLEL backends override the first arm, for opposite
     * reasons, so it is a fallback rather than a rule in force today. Snapmaker
     * U1 needs its channel_state latch because the per-tool motion sensor stays
     * true after an unload. Generic ToolChanger needs the narrower
     * `slot_index == current_tool`: its slots are physical toolheads that are
     * never EMPTY, so is_present() read true everywhere, which suppressed Load on
     * every tool and offered an unmount on tools sitting in their docks (#1199).
     *
     * AD5X IFS also overrides this so a runout that clears the head sensor
     * doesn't disable Unload on the slot the firmware reports as active — the
     * exact moment the user needs to recover (#995). Its base fallback is
     * unchanged: AD5X is a serial topology, so the rule below still yields
     * status == LOADED for it.
     *
     * Action gating only — display status is unaffected.
     *
     * @param slot_index Slot to query (0-based)
     * @return true if Unload should be offered (and Load suppressed) for this slot
     */
    /**
     * @brief Whether this backend can clear the toolhead with NO lane involved.
     *
     * Asked only in the unaccounted-filament case: the toolhead sensor reads
     * filament while the backend reports no seated lane, so every per-slot
     * unload path is unavailable by definition. What matters then is whether
     * the hardware has a lane-free way to heat, cut and retract.
     *
     * Drives the advice the pre-print warning gives, and whether the
     * unclaimed-toolhead prompt offers Unload (unaccounted_toolhead_clear_slot()). Telling a
     * user to pull filament out of a hot toolhead by hand is the right answer
     * on hardware with no cutter and the wrong one on hardware that can do it
     * itself, so the message asks this rather than assuming the worst.
     *
     * Default false: a backend that has not been shown to manage this must not
     * imply the printer will handle it.
     */
    [[nodiscard]] virtual bool can_clear_unaccounted_toolhead() const {
        return traits().can_clear_unaccounted_toolhead;
    }

    /**
     * @brief The unload_filament() target that clears filament at the toolhead
     *        no lane claims, where can_clear_unaccounted_toolhead() says the
     *        backend can.
     *
     * The active head by default: unload_filament(-1) resolves the channel
     * itself. A backend whose lane-free clear is its bypass unload answers
     * the bypass slot.
     */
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

    /**
     * @brief Whether the unload action on this slot performs a heated toolhead
     *        unload (true) versus a cold per-lane eject (false).
     *
     * The context menu uses this to label the action "Unload" vs "Eject" and to
     * dispatch the matching request. The default is a toolhead unload only when
     * the menu already considers the slot loaded.
     * AD5X IFS overrides it with seated-channel (IFS_STATUS Chan) authority so a
     * NON-seated lane reads "Eject" even when the firmware has dropped its
     * active-slot pointer and the recovery-broadened loaded_hint says otherwise.
     *
     * @param slot_index  Slot to query (0-based)
     * @param loaded_hint The menu's computed is_loaded snapshot for this slot
     * @return true if a heated toolhead unload should be offered/dispatched
     */
    [[nodiscard]] virtual bool slot_unloads_to_toolhead(int slot_index, bool loaded_hint) const {
        (void)slot_index;
        return loaded_hint;
    }

    /**
     * @brief Whether the backend can position the selector at a gate without loading.
     * @return true if select_gate() is implemented (selector-based systems only).
     */
    [[nodiscard]] bool supports_gate_select() const {
        return traits().supports_gate_select;
    }

    /**
     * @brief Whether the backend can probe gate sensors (MMU_CHECK_GATE).
     * @return true if check_gate()/check_all_gates() are implemented.
     */
    [[nodiscard]] bool supports_gate_check() const {
        return traits().supports_gate_check;
    }

    /**
     * @brief Cancel current operation
     *
     * Attempts to safely abort the current operation.
     * Not all operations can be cancelled.
     *
     * @return AmsError indicating if cancellation was accepted
     */
    virtual AmsError cancel() = 0;

    /**
     * @brief Klipper came back ready after a restart, which ended every
     *        firmware-side filament operation
     *
     * Drops a busy action (ams_action_is_busy()) back to IDLE locally, along
     * with any per-operation tracking the backend keeps, so tool changes and
     * filament ops are accepted again. Sends no G-code and reports no load or
     * unload outcome; ERROR and PAUSED stay, since those wait on the user.
     * Main thread, from AmsState's klippy_state observer. Default: nothing to end.
     */
    virtual void on_klipper_restarted() {}

    /**
     * @brief Klipper reads ready: the session's connect or a restart
     *
     * Fires once per klippy_state edge into READY, after on_klipper_restarted()
     * on a restart edge, and never while the state stays READY. A backend
     * started while Klipper was already ready has had no edge, so anything it
     * owes a ready Klipper it sends from start() too. Main thread, from
     * AmsState's klippy_state observer. Default: nothing to send.
     */
    virtual void on_klippy_ready() {}

    /// Klipper left ready: whatever its next start writes over still stands.
    /// Main thread, from AmsState's klippy_state observer.
    virtual void on_klippy_not_ready() {}

    /**
     * @brief The Moonraker connection dropped
     *
     * Nothing sent before the drop will be answered, and gcode cannot reach
     * the printer until the reconnect. A backend that sequences an operation
     * itself ends it here rather than waiting on acks. Main thread, from
     * AmsState's connection observer, on the edge out of CONNECTED. Default:
     * nothing to end.
     */
    virtual void on_connection_lost() {}

    /**
     * @brief Whether cancel() can reach what is running now
     *
     * False while the running operation holds something cancel() would queue
     * behind, so the UI withholds Abort rather than offering one that fails.
     */
    [[nodiscard]] virtual bool can_cancel_operation() const {
        return true;
    }

    /**
     * @brief Whether this backend's lane records have been read since its
     *        record store opened
     *
     * An edit before the first read would be written over records nobody has
     * seen, so lane editing waits for it. A backend with no record store is
     * always ready. Main thread.
     */
    [[nodiscard]] virtual bool lane_records_ready() const {
        return true;
    }

    // Resume Preparation

    /**
     * @brief Completion callback for prepare_for_resume()
     *
     * Always invoked on the main thread. Pass an AmsError with
     * AmsResult::SUCCESS to proceed with RESUME; any other result aborts
     * the resume sequence and surfaces a user-facing error.
     */
    using ResumeReadyCallback = std::function<void(const AmsError&)>;

    /**
     * @brief Backend-side preparation hook fired before a print Resume.
     *
     * Lets a backend run any device-specific recovery gcode (heating,
     * motor-engagement, encoder priming, etc.) before the caller dispatches
     * the RESUME macro. Implementations may detect their own stuck states
     * and either run a recovery sequence or no-op. The default implementation
     * is a no-op that invokes the callback immediately — appropriate when
     * Klipper's stock RESUME path is sufficient.
     *
     * Contract: on_ready is always invoked exactly once. It fires on the
     * main thread regardless of where the backend's gcode execution lands.
     * Pass AmsResult::SUCCESS to indicate the caller may proceed with
     * RESUME; any other result aborts the resume sequence and surfaces a
     * user-facing error.
     *
     * @param slot_index Active slot the caller intends to resume on
     *                   (-1 if no AMS context — backend may fall back to
     *                   whatever it considers "current")
     * @param on_ready   Callback fired when preparation is complete or
     *                   has failed
     */
    virtual void prepare_for_resume(int slot_index, ResumeReadyCallback on_ready) {
        (void)slot_index;
        if (on_ready) {
            on_ready(AmsErrorHelper::success());
        }
    }

    // Configuration Operations

    /**
     * @brief Apply a person's edit to a slot's filament information.
     *
     * Sets the color, material, and other filament info for a slot, stores it
     * where the backend keeps a person's edits, and writes it to firmware with
     * the backend's own commands (e.g., SET_COLOR, SET_MATERIAL, SET_SPOOL_ID
     * for AFC) so it survives a reboot.
     *
     * commit_user_edit() has already filed the edit as Pending on the lane; a
     * backend reports a refusal by returning an error, which withdraws it.
     *
     * @param slot_index Slot to update (0-based)
     * @param info New slot information (only filament fields used)
     * @return AmsError indicating if update succeeded
     */
    virtual AmsError apply_user_edit(int slot_index, const SlotInfo& info) = 0;

    /// True while @p slot_index's last apply_user_edit() waits on the
    /// firmware's answer, so the edit is not yet written. Takes the backend's
    /// own lock; never called with it held.
    [[nodiscard]] virtual bool firmware_edit_out(int slot_index) {
        (void)slot_index;
        return false;
    }

    /// Take off @p edit, the Pending record commit_user_edit() files, each
    /// field no source on this backend ever states back, and state the rest
    /// in the form its echo arrives in. A field left that nothing answers holds
    /// the lane's edit until the pending timeout. Takes the backend's own lock;
    /// never called with it held.
    virtual void narrow_edit_to_echoes(helix::ams::Observation& edit) const {
        (void)edit;
    }

    /**
     * @brief Repaint a slot from the lane model once its lane was written from outside.
     *
     * commit_user_edit() calls this after it files the user's declaration,
     * which it does only once apply_user_edit() has returned: a backend that
     * paints the slot from the lane inside apply_user_edit() painted the lane as
     * it stood before that filing. SpoolmanManager calls it after a fetch
     * changes the lane's Spoolman record or a denial drops it, with no frame to
     * follow. Either way a slot painted only while a frame is parsed would go on
     * showing the old value until the next frame. The default does nothing, for
     * a backend that keeps no such slot; AmsSubscriptionBackend repaints the one
     * its cached_slot_locked() names.
     *
     * @param slot_index Slot whose lane was written (0-based, global)
     */
    virtual void repaint_slot_from_lane(int slot_index) {
        (void)slot_index;
    }

    /**
     * @brief Apply a person's edit to a slot and record it on the slot's lane.
     *
     * The backend and lane half of AmsState::commit_slot_edit, which wraps it
     * with the Spoolman server's active spool, the identity cache and its own
     * sync. One method, so a test that edits a slot the way the application
     * does runs this code rather than a copy of it.
     *
     * The edit is filed on the lane as Pending (user_edit_observation()) before
     * apply_user_edit() writes it, so the lane shows it at once; the write's
     * echo, a failure or kPendingWriteTimeout withdraws it. A refused edit
     * withdraws it at once; one marked AmsError::partially_applied carries on,
     * because what reached firmware is applied. A different spool takes the
     * catalog pick off the slot. An edit whose mapped_tool matches @p original's
     * leaves the lane on the tool it serves now, however old the snapshot is.
     *
     * An edit that keeps a spool applies keep_spool_owned_identity(): the
     * spool's material, brand, spool name and vendor id, read from the lane's
     * Spoolman record, stand in for the edit's. When the edit had moved one of
     * them, the rest of the edit is still applied, and the result is an
     * AmsResult::WRONG_STATE error marked partially_applied, so the caller
     * tells the user what was kept.
     *
     * @warning Call without holding mutex_: apply_user_edit() takes it, and so
     *          does a backend's repaint_slot_from_lane().
     *
     * @param slot_index Slot to edit (0-based, global)
     * @param original   The slot as the editor opened on it
     * @param info       The slot as the editor committed it
     * @return apply_user_edit()'s result, or the partially applied error above
     *         when that call succeeded
     */
    AmsError commit_user_edit(int slot_index, const SlotInfo& original, const SlotInfo& info);

    /**
     * @brief Persist only a slot's filament weight (consumption tracking)
     *
     * Called by the consumption sink once per metered delta during a print.
     * Unlike apply_user_edit(), this updates ONLY remaining/total weight and MUST
     * NOT touch material, color, or user-lock state, and MUST NOT re-emit any
     * firmware-facing color/material write. An automated weight tracker has no
     * business asserting filament identity — doing so clobbers an externally
     * changed material on backends that round-trip identity through a shared
     * firmware store (#981, AD5X native ZMOD: a 60 s weight persist rewrote
     * ffmType and reverted the user's material).
     *
     * Backends implement update_slot_weight_impl(); this wrapper is
     * deliberately not virtual so no backend can take the weight without the
     * lane record. Weight arrives from the consumption tracker and from
     * Spoolman, neither of which is a backend, so this is the only place it
     * reaches the lane model.
     *
     * @param slot_index Slot to update (0-based)
     * @param remaining_weight_g New remaining weight in grams (>= 0)
     * @param total_weight_g Total weight in grams, or < 0 to leave unchanged
     * @param persist If true, persist to the slot's durable store; else in-memory only
     */
    void update_slot_weight(int slot_index, float remaining_weight_g, float total_weight_g,
                            bool persist);

    /**
     * @brief The backend half of update_slot_weight().
     *
     * Reached only through that wrapper, which files the meter reading on the
     * lane before calling it. The default repaints the slot from the lane, so
     * the reading shows wherever no stronger source states a weight, and hands
     * a persist to persist_slot_weight(). A persist never goes through
     * apply_user_edit(): that is the edit path, which restates identity to
     * firmware, and a meter states none.
     */
    virtual void update_slot_weight_impl(int slot_index, float remaining_weight_g,
                                         float total_weight_g, bool persist) {
        repaint_slot_from_lane(slot_index);
        if (persist) {
            persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
        }
    }

    /**
     * @brief Write a slot's weight to the backend's durable stores, and nothing else.
     *
     * The persist half of the default update_slot_weight_impl(), reached once the
     * live slot already holds the weight. The default writes nothing, for a
     * backend with no durable home for a weight. An override amends the weights
     * onto the slot's stored record, whose identity stands, and
     * writes any weight store firmware keeps; it restates no identity.
     *
     * @param slot_index Slot to update (0-based)
     * @param remaining_weight_g New remaining weight in grams
     * @param total_weight_g Total weight in grams, or < 0 to leave unchanged
     */
    virtual void persist_slot_weight(int slot_index, float remaining_weight_g,
                                     float total_weight_g) {
        (void)slot_index;
        (void)remaining_weight_g;
        (void)total_weight_g;
    }

    /**
     * @brief Amend a slot's stored record with what the lane's Spoolman record states.
     *
     * The durable half of a Spoolman filing. SpoolmanManager files the spool on
     * the lane and calls this, so the record a restart reloads carries the
     * identity the server last stated rather than the one the record was
     * written with. A lane with no Spoolman record on it is left alone.
     *
     * @param slot_index Slot to amend (0-based, global)
     */
    void persist_external_identity(int slot_index);

    /**
     * @brief The backend half of persist_external_identity().
     *
     * Reached only through that wrapper, which reads the lane. The default
     * writes nothing, for a backend that keeps no stored record. An override
     * amends the record it holds for @p slot_index and writes no identity to
     * firmware: the server is where this identity came from, and a persist is
     * not an edit.
     *
     * @param slot_index Slot to amend (0-based, global)
     * @param spoolman   The lane's Spoolman record
     */
    virtual void persist_external_identity_impl(int slot_index,
                                                const helix::ams::Observation& spoolman) {
        (void)slot_index;
        (void)spoolman;
    }

    /**
     * @brief Aim a tool at a slot, on purpose.
     *
     * The one entry point for a deliberate tool-to-lane assignment. Every
     * caller reaching a backend's mapping verb comes through here, so this is
     * also where the choice is recorded: a routing a user built is worth
     * believing even when its shape looks degenerate, and nothing downstream
     * can recover that from the numbers alone.
     *
     * Backends implement set_tool_mapping_impl(); this wrapper is deliberately
     * not virtual so no backend can take the write without the record.
     *
     * @param tool_number Tool number (0-based)
     * @param slot_index Slot to map to (0-based)
     * @return AmsError indicating if mapping was set
     */
    AmsError set_tool_mapping(int tool_number, int slot_index);

    /**
     * @brief Whether set_tool_mapping() would refuse this assignment.
     *
     * The checks a backend's mapping verb makes before it sends anything, run
     * without sending. Every set_tool_mapping_impl() starts from this, so the
     * answer is the refusal itself rather than a guess at it. Success means
     * this side would send the verb, not that the printer will accept it.
     */
    [[nodiscard]] virtual AmsError can_set_tool_mapping(int tool_number, int slot_index) const = 0;

    /**
     * @brief What stands behind the routing get_tool_mapping() reports.
     *
     * Composes the two things this class can see: a printer that echoes its
     * own table (reports_firmware_tool_mapping()) has stated what will print,
     * and a tool aimed from our UI that still sits where it was put is the
     * user's own answer. A backend that neither echoes nor has been driven
     * reports Unvouched, which keeps consumers on whatever they do when nobody
     * can vouch.
     */
    [[nodiscard]] helix::printer::ToolMappingOrigin tool_mapping_origin() const;

    /**
     * @brief Drop a lane's standing user declarations and override record.
     *
     * The lane half of a clear: resets the lane to what the machine reports
     * (reset_lane_to_machine_readings) and erases the FilamentSlotOverride for
     * @p slot_index from both the in-memory map and the persisted
     * FilamentSlotOverrideStore, then announces the slot so the cleared state
     * is visible on the very next read. The Clear Spool gesture calls this
     * behind AmsState::commit_slot_edit, which owns the other half - the
     * Spoolman server unlink and the ToolState clear - so this method never
     * stands in for the commit (bundle F2LNLQCC).
     *
     * Every lane-holding backend implements this. Safe to call from the UI
     * thread. Backends lock their own mutex_ for the
     * in-memory mutation and submit the store clear asynchronously.
     *
     * @param slot_index Slot to clear (0-based, global)
     */
    virtual void clear_slot_override(int slot_index) {
        (void)slot_index;
    }

    /// Whether an edit can give a lane several colors here: this backend keeps
    /// a lane's multi-color list and its mode (SlotInfo::multi_color_hexes,
    /// color_mode) in a record of its own. Where it cannot, a lane linked to a
    /// Spoolman spool still can, through the spool's filament.
    [[nodiscard]] virtual bool stores_multi_color() const {
        return false;
    }

    /// Whether this backend keeps the printer's bypass spool record among its
    /// own lane records. AmsState asks the primary backend; with no backend
    /// that answers, AmsState keeps the record in lane_data itself.
    [[nodiscard]] virtual bool holds_bypass_record() const {
        return false;
    }

    /// How many reads of its lane records this backend has filed. A caller
    /// waiting on a write compares two answers to tell a fresh read.
    [[nodiscard]] virtual uint64_t lane_record_reads() const {
        return 0;
    }

    /// Whether this backend keeps its lane records, the bypass record among
    /// them, outside lane_data, where AmsState's own store does not read.
    [[nodiscard]] virtual bool lane_records_private() const {
        return false;
    }

    /// The bypass spool's record as the last read of this backend's lane
    /// records found it; nullopt when there is none.
    [[nodiscard]] virtual std::optional<helix::ams::FilamentSlotOverride> bypass_record() const {
        return std::nullopt;
    }

    /// Write @p record as the bypass spool's lane record, or delete it when
    /// @p record is null. A failed write or deletion withdraws the bypass lane's
    /// pending edit; the read that follows a write files the echo, and a deletion
    /// that lands acknowledges it.
    virtual void publish_external_spool_lane(const helix::ams::FilamentSlotOverride* record) {
        (void)record;
    }

    // Bypass Mode Operations

    /**
     * @brief Enable bypass mode
     *
     * Activates bypass mode where an external spool feeds directly to the
     * toolhead, bypassing the MMU/hub system. Sets current_slot to -2.
     *
     * Not all backends support bypass mode - check supports_bypass flag. The
     * defaults of these three are a backend that has none.
     *
     * @return AmsError indicating if bypass was enabled
     */
    virtual AmsError enable_bypass() {
        return AmsErrorHelper::not_supported("Bypass");
    }

    /**
     * @brief Disable bypass mode
     *
     * Deactivates bypass mode. Filament should be unloaded from toolhead first.
     *
     * @return AmsError indicating if bypass was disabled
     */
    virtual AmsError disable_bypass() {
        return AmsErrorHelper::not_supported("Bypass");
    }

    /**
     * @brief Check if bypass mode is currently active
     * @return true if bypass is active (current_slot == -2)
     */
    [[nodiscard]] virtual bool is_bypass_active() const {
        return false;
    }

    /**
     * @brief What the firmware itself reports about its external spool holder.
     *
     * Presence (SlotInfo::status) and any spool data the firmware keeps for the
     * holder. nullopt when the firmware reports nothing about it, which is
     * not the same as an empty holder: then nothing is known. Default: nullopt.
     */
    [[nodiscard]] virtual std::optional<SlotInfo> external_spool_reading() const {
        return std::nullopt;
    }

    // Environment zones

    /**
     * @brief The environment zones this system exposes.
     *
     * A zone is one thing the user monitors and maybe drives. It is per-unit on a
     * rig with one enclosure and per-lane on a rig with a sensor in every lane, and
     * which one it is a backend answer. Callers select, render and control zones and
     * never ask which vendor produced them.
     *
     * The default derives zones from what every backend already publishes: a
     * unit-level sensor makes the unit one zone, per-slot sensors make one zone per
     * lane, and a unit with neither a sensor nor a dryer (IDryer, ams_dryer.h)
     * contributes nothing. The default cannot express a per-lane heater; a backend whose hardware
     * does overrides this.
     *
     * @param unit Unit to scope to, or -1 for every zone on the printer
     * @return Zones ordered by unit, then by lowest gate
     */
    [[nodiscard]] virtual std::vector<helix::printer::EnvironmentZone>
    get_environment_zones(int unit = -1) const;

    // Endless Spool Control

    /**
     * @brief What this backend can do about endless spool.
     *
     * The single source of truth for all three axes (availability / enabled /
     * editability). `AmsSystemInfo::endless_spool_enabled` is a transport
     * carrier that overrides read from, never a second answer.
     *
     * @note Overrides take the backend's own `mutex_`; callers must NOT hold it.
     * @return Default: Unsupported, nothing enabled, read-only.
     */
    [[nodiscard]] virtual helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const {
        return {};
    }

    /**
     * @brief The endless-spool relation for the whole system.
     *
     * Groups, not per-slot successors - see helix::printer::EndlessSpoolConfig.
     * Project with helix::printer::endless_spool_backup_edges() /
     * endless_spool_backup_for() when a consumer needs one backup per slot.
     *
     * Backends whose mapping lives in a SlotRegistry build this in one line:
     * lock `mutex_`, then
     * `endless_spool_config_from_edges(slots_.backup_edges())`. The registry and
     * the mutex are declared in the derived classes (`slots_` per backend,
     * `mutex_` on AmsSubscriptionBackend), so the base cannot lock on their
     * behalf; what the base owns is the shared loop.
     *
     * @note Overrides take the backend's own `mutex_`; callers must NOT hold it.
     * @return Default: an empty relation.
     */
    [[nodiscard]] virtual helix::printer::EndlessSpoolConfig get_endless_spool_config() const {
        return {};
    }

    /**
     * @brief The slot a runout of @p slot continues from, as far as the backend
     *        can tell.
     *
     * A slot index, -1 when a runout of this slot has nothing to switch to, or
     * nullopt when the backend cannot answer per slot (the firmware picks the
     * spool at runout time and says nothing in advance).
     *
     * @note Holds no lock; overrides take `mutex_` themselves.
     * @return Default: the projection of get_endless_spool_config() wherever
     *         the relation is the UI's to edit or the backend publishes one;
     *         nullopt otherwise.
     */
    [[nodiscard]] virtual std::optional<int> runout_backup_for(int slot) const;

    /**
     * @brief Set (or clear, with -1) one slot's endless-spool backup.
     *
     * **Deliberately NOT virtual.** Every rejection lives here so the wording
     * cannot drift between backends. Backends implement
     * apply_endless_spool_backup() and supply transport only.
     *
     * Rejects, in order: feature unavailable; feature read-only (with the
     * translated restriction reason); backend not ready; `slot_index` out of
     * range; `backup_slot` out of range; `backup_slot == slot_index`.
     *
     * @note Holds no lock. Calls get_endless_spool_capabilities() and
     *       endless_spool_slot_count(), both of which take `mutex_` themselves,
     *       then hands off to the hook with no lock held.
     * @param slot_index Source slot.
     * @param backup_slot Backup slot, or -1 to clear.
     */
    AmsError set_endless_spool_backup(int slot_index, int backup_slot);

    /**
     * @brief Switch Endless Spool on or off.
     *
     * **Deliberately NOT virtual**, like set_endless_spool_backup(): the
     * refusals live here, and backends supply the command through
     * apply_endless_spool_enabled(). Rejects when the feature is unavailable or
     * not EndlessSpoolCapabilities::switchable.
     *
     * @note Holds no lock.
     */
    AmsError set_endless_spool_enabled(bool enabled);

    /**
     * @brief May @p backup_slot stand in for @p slot_index?
     *
     * Backends own the eligibility rule. The base default asks two questions in
     * order: filament::materials_compatible() decides the polymer, and
     * filament::grades_match() decides the grade, so a filled variant of the
     * right polymer comes back as GradeDiffers rather than being waved through.
     * An unlabelled lane on either side stays Eligible - the user simply has
     * not filled it in yet, and blocking on that helps nobody.
     *
     * AD5X IFS overrides with the stricter rule its firmware actually enforces:
     * exact material AND exact colour AND the port reporting filament present.
     *
     * @note Holds no lock; reads through get_slot_info(), which takes `mutex_`.
     */
    [[nodiscard]] virtual helix::printer::BackupEligibility
    endless_spool_backup_eligibility(int slot_index, int backup_slot) const;

    /**
     * @brief Reset all tool mappings to defaults
     *
     * Resets tool-to-slot mappings to their original/default configuration.
     * Default behavior is typically 1:1 mapping (T0→Slot0, T1→Slot1, etc.).
     *
     * @return AmsError with result
     */
    virtual AmsError reset_tool_mappings() {
        return AmsErrorHelper::not_supported("Reset tool mappings");
    }

    /**
     * @brief Clear every endless-spool backup.
     *
     * The base walks set_endless_spool_backup(slot, -1) over every slot,
     * continuing past failures so it clears as many as it can, and returns the
     * first error. Every editable backend gets this generic loop. Happy Hare overrides because its
     * firmware has a real primitive (`MMU_ENDLESS_SPOOL RESET=1`).
     *
     * @note Holds no lock.
     */
    virtual AmsError reset_endless_spool();

  protected:
    /**
     * @brief Transport-only hook behind set_endless_spool_backup().
     *
     * Reached ONLY after the base accepted the write, so implementations must
     * not re-check availability, editability, ranges or self-backup - and must
     * not mutate any local mirror of the mapping before their transport has
     * accepted it (a rejected G-code would leave the mirror desynced from the
     * printer).
     *
     * @note Called with NO backend lock held. Take `mutex_` yourself for state.
     */
    virtual AmsError apply_endless_spool_backup(int slot_index, int backup_slot) {
        (void)slot_index;
        (void)backup_slot;
        return AmsErrorHelper::not_supported("Endless spool");
    }

    /**
     * @brief Command-only hook behind set_endless_spool_enabled().
     *
     * Reached only after the base accepted the request, for a backend that
     * reports EndlessSpoolCapabilities::switchable.
     *
     * @note Called with NO backend lock held.
     */
    virtual AmsError apply_endless_spool_enabled(bool enabled) {
        (void)enabled;
        return AmsErrorHelper::not_supported("Endless Spool");
    }

    /**
     * @brief How many slots the endless-spool relation spans.
     *
     * Drives the range validation and reset loop above. It is
     * `get_system_info().total_slots`, so a backend that has not reported its
     * slots yet answers 0, which those callers refuse as not ready.
     *
     * @note Holds no lock; it reads through get_system_info(), which takes
     *       `mutex_`.
     */
    [[nodiscard]] int endless_spool_slot_count() const;

  public:
    // Tool Mapping Control

    /**
     * @brief Get current tool-to-slot mapping
     *
     * Returns the mapping from tool number to slot index.
     * The vector index represents the tool number, and the value at that
     * index is the slot that tool maps to.
     *
     * @return Vector where index=tool, value=slot (empty if not supported)
     *
     * AmsSubscriptionBackend answers from `system_info_.tool_to_slot_map`, so a
     * backend whose frames fill that map overrides nothing here.
     */
    [[nodiscard]] virtual std::vector<int> get_tool_mapping() const {
        return {};
    }

    /**
     * @brief Does the firmware return its routing to identity when each print ends?
     *
     * Then a print whose start writes no map runs file tool n at slot n, so a
     * reprint with an unknown routing can still tell the firmware which slots
     * the file uses (IPrintRouting::build_unrouted_preprint_gcode()) without writing a map.
     * Without it, that reprint sends only the routing-free part of the
     * pre-print step.
     *
     * Default false.
     */
    [[nodiscard]] bool print_routing_resets_to_identity() const {
        return traits().print_routing_resets_to_identity;
    }

    /**
     * @brief Does this backend echo its tool mapping back from the printer?
     *
     * get_tool_mapping() is written from two directions — a backend updates it
     * optimistically inside set_tool_mapping() before the gcode is even sent,
     * and (on some backends) the subscription parser overwrites it with what
     * the firmware actually reports. Only the second is proof.
     *
     * Backends that answer true must also advance
     * firmware_tool_mapping_generation() on every firmware-sourced write, so a
     * caller can distinguish confirmation from its own echo.
     *
     * Default false: the caller must then fall back to treating a command sent
     * to a ready Klipper as delivered. That is weaker, but it is honest — and
     * far better than waiting forever for a confirmation that cannot arrive
     * (which would strand the pending-remap record, #1270).
     */
    [[nodiscard]] virtual bool reports_firmware_tool_mapping() const {
        return false;
    }

    /**
     * @brief Monotonic count of firmware-sourced tool-mapping writes.
     *
     * Meaningful only when reports_firmware_tool_mapping() is true. Advances
     * when the printer tells us a mapping; never when we write our own intent.
     */
    [[nodiscard]] virtual uint64_t firmware_tool_mapping_generation() const {
        return 0;
    }

    /**
     * @brief Has the printer itself stated this backend's tool table?
     *
     * True once an echoing backend has parsed at least one firmware-sourced
     * table. Before that, get_tool_mapping() holds only defaults and our own
     * optimistic writes, which say nothing about what the printer routes by.
     */
    [[nodiscard]] bool firmware_reported_tool_mapping() const;

#if HELIX_HAS_TOOL_MAP_EDITOR
    // Whole-map editing (the Tool Map editor).

    /// How aiming one tool at a lane moves the others: Swap where the remap
    /// verb trades the two lanes' tools (BackendTraits::remap_swaps_lanes, AFC
    /// SET_MAP), else Assign. The editor previews with it, so it shows what
    /// the firmware will end up with.
    [[nodiscard]] helix::printer::ToolRemapShape tool_remap_shape() const {
        return traits().remap_swaps_lanes ? helix::printer::ToolRemapShape::Swap
                                          : helix::printer::ToolRemapShape::Assign;
    }

    /// The configured defaults Reset stages, in tool_map_state()'s shape, or
    /// nullopt when the backend cannot state them (Reset is then not offered).
    [[nodiscard]] virtual std::optional<helix::printer::ToolMapState> tool_map_defaults() const {
        return std::nullopt;
    }

    /// Whether the editor may change the tool half: a backend that owns a
    /// tool table and would accept aiming T0 at its current lane.
    [[nodiscard]] bool tool_map_tools_editable() const;

    /// The live routing in the editor's shape: get_tool_mapping() plus the
    /// endless-spool relation as endless_spool_draft_vector() writes it.
    [[nodiscard]] helix::printer::ToolMapState tool_map_state() const;

    /**
     * @brief Send a whole edited map as one batch.
     *
     * Deliberately NOT virtual, like set_tool_mapping(). Sends only the halves
     * that differ from tool_map_state(). Every changed tool passes
     * can_set_tool_mapping() and the endless-spool half passes the
     * capability and range checks before anything is sent, so a refusal sends
     * nothing. Each changed tool is recorded as aimed on purpose, as
     * set_tool_mapping() records it.
     *
     * @note Holds no lock; the hooks take `mutex_` themselves.
     */
    AmsError apply_tool_map(const helix::printer::ToolMapState& target);

  protected:
    /// Transport for the tool half of apply_tool_map(), reached after every
    /// check passed. Default: set_tool_mapping_impl() per changed tool.
    virtual AmsError apply_tool_mapping_batch(const std::vector<int>& target);

    /// Transport for the endless-spool half, in endless_spool_draft_vector()'s
    /// shape. Default: apply_endless_spool_backup() per changed slot for a
    /// PerSlot backend; a Group backend overrides.
    virtual AmsError apply_endless_spool_batch(const std::vector<int>& target);
#endif // HELIX_HAS_TOOL_MAP_EDITOR

  public:
    // Device-Specific Actions

    /**
     * @brief Get available device sections for this backend
     *
     * Sections group related actions (e.g., "Calibration", "Speed Settings").
     * UI renders sections in display_order.
     *
     * @return Vector of DeviceSection (empty if no device-specific features)
     */
    [[nodiscard]] virtual std::vector<helix::printer::DeviceSection> get_device_sections() const {
        return {};
    }

    /**
     * @brief Get available device actions
     *
     * Returns all device-specific actions. UI groups them by section ID.
     *
     * @return Vector of DeviceAction (empty if no device-specific features)
     */
    [[nodiscard]] virtual std::vector<helix::printer::DeviceAction> get_device_actions() const {
        return {};
    }

    /**
     * @brief Execute a device action
     *
     * @param action_id The action ID from get_device_actions()
     * @param value Optional value for toggles/sliders/dropdowns
     * @return AmsError indicating success/failure
     */
    virtual AmsError execute_device_action(const std::string& action_id,
                                           const std::any& value = {}) {
        (void)action_id;
        (void)value;
        return AmsErrorHelper::not_supported("Device actions");
    }

    /// Called once with the outcome of a tracked device action, on the main thread.
    using DeviceActionDone = std::function<void(const AmsError& result)>;

    /**
     * @brief Execute a device action and report when it ends
     *
     * For an action the printer answers later (a calibration, a tool cycle, a
     * setting it can refuse): the returned AmsError says whether it was sent,
     * @p on_done how it ended. @p on_done is not called when the send itself is
     * refused. A backend that does not override this ends an action when
     * execute_device_action() returns.
     *
     * @param action_id The action ID from get_device_actions()
     * @param value Optional value for toggles/sliders/dropdowns
     * @param on_done Called once with the result, on the main thread
     * @return AmsError indicating whether the action was sent
     */
    virtual AmsError run_device_action(const std::string& action_id, const std::any& value,
                                       DeviceActionDone on_done) {
        AmsError result = execute_device_action(action_id, value);
        if (result.success() && on_done) {
            on_done(result);
        }
        return result;
    }

    /**
     * @brief The firmware's own per-head nozzle call
     *
     * Executes a nozzle_size::ChangePlan of kind VendorRpc: @p params as the plan
     * made them. @p on_done reports the firmware's answer on the main thread.
     * Backends without such a record refuse.
     */
    virtual AmsError change_nozzle(const nlohmann::json& params, DeviceActionDone on_done) {
        (void)params;
        (void)on_done;
        return AmsErrorHelper::not_supported("Nozzle size");
    }

    /// A run_device_action() has been sent and has not reported its end. While
    /// it holds, filament ops and other machine-moving actions are refused.
    [[nodiscard]] virtual bool device_action_running() const {
        return false;
    }

    // Capability Queries

    /**
     * @brief How this backend maps tool numbers to filament slots.
     *
     * Used by the preflight filament validator to decide whether the slicer's
     * Tx tool-change commands need to be rewritten before the print starts, or
     * whether the backend handles routing internally.
     *
     *  None        : base / default; no multi-tool routing (single-extruder,
     *                 no AMS attached)
     *  Native      : backend owns the T0..Tn → slot mapping internally
     *                 (Happy Hare, AFC, CFS, AD5X IFS, ToolChanger); helix
     *                 does NOT rewrite gcode
     *  GcodeRewrite: helix must rewrite Tx commands in the gcode file because
     *                 the firmware has no internal tool-routing table (a tool
     *                 changer driving swaps with its own T<n> macros rather
     *                 than klipper-toolchanger)
     *  PrePrintSend: backend emits firmware-native print_task_config gcode
     *                 (SET_PRINT_USED_EXTRUDERS / SET_PRINT_EXTRUDER_MAP) before
     *                 PRINT_START; no gcode-file rewrite (Snapmaker U1)
     */
    enum class RemapStrategy { None, Native, GcodeRewrite, PrePrintSend };

    /**
     * @brief Get the tool-remapping strategy for this backend.
     *
     * Default: RemapStrategy::None (base class / no-AMS path).
     * Overridden per backend — see RemapStrategy doc above.
     */
    [[nodiscard]] virtual RemapStrategy get_remap_strategy() const {
        return RemapStrategy::None;
    }

    /**
     * @brief Is the declared remap strategy usable RIGHT NOW?
     *
     * The axis get_remap_strategy() cannot express: a backend can be BUILT to
     * remap and not be able to yet, because the firmware object it writes
     * through has not been discovered. This is THE place readiness lives — a
     * second gate elsewhere is precisely how two answers to one question drifted
     * apart before, with get_remap_strategy() saying Native unconditionally
     * while a separate capability query said "not supported".
     *
     * Default true: a backend with no discovery step is ready on construction.
     * Override only where a real gate exists (AD5X IFS: `_IFS_VARS`).
     *
     * Ask it through helix::printer::can_remap(), not directly — readiness on
     * its own is true for every backend that never had a route to begin with.
     *
     * @note Backends whose gate lives under a mutex must take it here.
     */
    [[nodiscard]] virtual bool remap_ready() const {
        return true;
    }

    /**
     * @brief Does this backend own a tool->slot table worth building a
     *        ToolTopology from?
     *
     * A DIFFERENT question from remap capability, and the two part company on
     * shipped hardware. The Snapmaker U1 carries out every remap the user picks,
     * through its pre-print send, and owns no such table: its extruders are
     * independent, so ToolState's extruder enumeration is the correct model and
     * an AMS topology would be a fiction. Answer this only about the table.
     *
     * Default false. Override true where get_tool_mapping() returns a real
     * per-tool table — the lane-multiplexing backends, and the tool changer
     * whose table is identity but real.
     */
    [[nodiscard]] virtual bool owns_tool_mapping_table() const {
        return false;
    }

    /**
     * @brief Does each lane answer to at most one G-code tool number?
     *
     * True where the routing table gives a lane a single number, so two of a
     * file's tools routed to one lane cannot both print from it: one of them
     * would run on whatever lane the table moves it to. A print start refuses
     * such a map (gate_shared_lane_remap()). Default false: a lane-multiplexing
     * system feeds one lane to any number of tools.
     */
    [[nodiscard]] virtual bool lane_answers_to_one_tool() const {
        return false;
    }

    /**
     * @brief Whether a tool number names a lane rather than a head.
     *
     * Where it does, T<n> loads the lane its map names, on whichever head that
     * lane feeds, so a head is never called by a tool number
     * (helix::head_identity()). A backend multiplexing lanes through a table
     * answers true; a tool changer, whose tools are its heads, answers false.
     * Asked only of a backend that owns a table.
     */
    [[nodiscard]] virtual bool tool_numbers_name_lanes() const {
        return owns_tool_mapping_table();
    }

    /**
     * @brief Whether the idle filament-runout guidance modal should be suppressed.
     *
     * Some backends (Snapmaker U1) drive load/unload entirely on their own, so an
     * idle lane going empty — a hand-pull or a lane simply left unloaded — needs no
     * operator action and the runout-guidance modal is just noise. Backends that
     * require manual intervention keep the idle modal. Mid-print runout is a
     * separate path and is unaffected by this flag.
     *
     * @return true to suppress the idle runout modal for this backend
     */
    [[nodiscard]] bool should_suppress_idle_runout_modal() const {
        return traits().should_suppress_idle_runout_modal;
    }

    /**
     * @brief Whether this backend surfaces its own runout fault, and so owns the
     *        runout surface for the printer it is on.
     *
     * One rule for both channels of the error architecture
     * (docs/devel/FILAMENT_MANAGEMENT.md, "Two error channels"): exactly one
     * surface per printer. A backend that raises its own runout event through
     * classify_error() or current_error() already tells the user what happened,
     * with recovery buttons derived from live hardware state, so the generic
     * sensor-driven runout modal stands down for it. A backend that raises no
     * runout fault owns nothing: suppressing the generic modal for it would leave
     * the user with no runout notification at all, so it stays false.
     *
     * @return true if the generic runout modal must stand down for this backend
     */
    [[nodiscard]] bool raises_runout_fault() const {
        return traits().raises_runout_fault;
    }

    /**
     * @brief Whether the backend's runout fault is already on screen WHILE A JOB
     *        HOLDS THE MACHINE.
     *
     * The phase-aware sibling of raises_runout_fault(): when true, the sensor-edge
     * runout toast only restates the backend's own prompt and stands down. A backend
     * whose fault arrives later than the sensor edge (AD5X IFS) leaves this false,
     * because quieting the toast there would open a silent window.
     */
    [[nodiscard]] bool raises_runout_fault_during_job() const {
        return traits().raises_runout_fault_during_job;
    }

    /**
     * @brief Whether the firmware parks filament off the toolhead between prints.
     *
     * Its hub or box holds the filament while idle, so the toolhead sensor going empty
     * then is firmware behaviour rather than a user-facing event: no removal toast.
     */
    [[nodiscard]] bool parks_filament_off_toolhead_when_idle() const {
        return traits().parks_filament_off_toolhead_when_idle;
    }

    /**
     * @brief Whether the reported bypass position is virtual rather than physical.
     *
     * True on a backend whose firmware publishes a bypass sensor whether or not
     * the user has anything wired to it, so `supports_bypass` alone cannot tell
     * a real bypass position from a phantom one. The bypass node on the
     * filament path is hidden while bypass is disengaged on such a backend,
     * unless the user opts back in via the always-show setting; on a backend
     * with a physical bypass the node stays visible whenever supported.
     *
     * @return true if bypass support is reported even with no bypass hardware
     */
    [[nodiscard]] bool bypass_is_virtual() const {
        return traits().bypass_is_virtual;
    }

    /**
     * @brief Whether the UI may synthesise a prerequisite operation on the
     *        user's behalf to make a requested action succeed.
     *
     * When false, the UI issues exactly ONE command per user action and lets
     * the backend refuse if the machine is not in a state to accept it. When
     * true, the UI may chain — e.g. unload the loaded slot first, then enable
     * bypass once the unload completes.
     *
     * AFC and Happy Hare users have a console and expect the screen to pass
     * their commands straight through; a bypass toggle that quietly ejects the
     * filament in the toolhead is a command they never issued
     * (prestonbrown/helixscreen#1229). OEM backends (CFS, ACE, AD5X IFS,
     * Snapmaker, QIDI) have no console fallback, so the chaining is the only
     * way their users can reach the desired state and it stays enabled.
     *
     * @return true if the UI may issue an implicit prerequisite command
     */
    [[nodiscard]] bool allows_implicit_chaining() const {
        return traits().allows_implicit_chaining;
    }

    /**
     * @brief Whether each slot has a physical tray/housing to draw in the AMS detail view.
     *
     * Selector/hub and box systems have a physical tray; tool changers give each
     * tool its own independent toolhead with no shared tray/housing, so the tray
     * graphic is hidden for them.
     *
     * @return true if a physical tray should be drawn
     */
    [[nodiscard]] bool has_physical_tray() const {
        return traits().has_physical_tray;
    }

    /**
     * @brief Whether get_slot_info(i).status says anything about filament.
     *
     * A backend whose slot status tracks something else (a tool changer's dock
     * state) answers false, and the pre-print check then takes a RUNOUT sensor
     * mapped to that slot as the slot's filament reading.
     */
    [[nodiscard]] bool slot_status_tracks_filament() const {
        return traits().slot_status_tracks_filament;
    }

    /**
     * @brief Whether the per-slot tool badge ("T0", "T1", ...) should be hidden.
     *
     * AmsBackendToolChanger suppresses it; every other backend shows it.
     *
     * The badge carries the T-number. ams_slot_view.xml renders exactly three
     * things per slot: material_label (material name, or "Empty"),
     * status_badge/slot_badge_label (the SLOT number) and tool_badge (the
     * T-number). Slot number and T-number are the same thing only while the
     * mapping is identity - ASSIGN_TOOL can point a G-code T-number at any
     * physical tool - so on a remapped tool changer the badge is the only
     * per-slot indication of which T-number a toolhead answers to, and hiding it
     * loses that.
     *
     * Weigh that against the clutter it costs before changing the override:
     * suppression predates ASSIGN_TOOL remapping support, and an earlier
     * revision of this comment justified it as redundant with a toolhead label
     * below each slot, which the XML does not have.
     *
     * @return true to hide the per-slot tool badge
     */
    [[nodiscard]] bool should_hide_slot_tool_badge() const {
        return traits().should_hide_slot_tool_badge;
    }

    /**
     * @brief The word this backend's hardware uses for one filament position.
     *
     * Display code composes it with a 1-based number. Returned as an enum so a
     * caller cannot compare the wrong spelling and silently get the default.
     *
     * @return the backend's noun; Slot by default
     */
    [[nodiscard]] helix::ui::LaneNoun lane_noun() const {
        return traits().lane_noun;
    }

    /**
     * @brief The name the hardware prints on a lane, when it is not a number.
     *
     * Most backends number their lanes and lane_label() spells them ("Slot 3").
     * A backend whose hardware labels each lane with its own name returns that
     * name, and a list of lanes shows it in place of the numbered label.
     *
     * @param global_slot global index of the lane
     * @return the lane's own name; empty for a numbered lane or an index with no lane
     */
    [[nodiscard]] virtual std::string lane_name(int global_slot) const {
        (void)global_slot;
        return {};
    }

    /// The name a tag reader reports @p slot_index's lane by (SPEC.md §2.4:
    /// lanes named as the producer names them); empty when the lane has none.
    /// Called without the backend's lock. Defaults to lane_name().
    [[nodiscard]] virtual std::string tag_lane_name(int slot_index) const {
        return lane_name(slot_index);
    }

    /**
     * @brief The word this backend's hardware uses for the printing end.
     *
     * Distinct from lane_noun(): most backends use one noun for both the
     * filament lane and the print position, but a backend whose hardware uses
     * two different words for the two 1:1 things sets both.
     *
     * @return the backend's noun for a tool/nozzle position; Tool by default
     */
    [[nodiscard]] helix::ui::LaneNoun tool_noun() const {
        return traits().tool_noun;
    }

    /// How this printer numbers its tools where a number stands alone ("1" or "T0").
    /// Physical unless the backend knows the machine is labeled with G-code names.
    [[nodiscard]] helix::ui::ToolNumberStyle tool_number_style() const {
        return traits().tool_number_style;
    }

    /// tool_number_style() with the per-printer Tool Numbers setting applied: the
    /// style this backend's own messages spell a tool in.
    [[nodiscard]] helix::ui::ToolNumberStyle display_tool_number_style() const {
        return helix::ui::tool_number_style_with_setting(tool_number_style());
    }

    /**
     * @brief Whether the machine has no automatic filament unload.
     *
     * True when removing filament is the user's job: they cut it at the head and
     * pull it out by hand, and nothing the backend can send changes that. A UI
     * surface whose intent is "take the filament out" asks this first and, when
     * true, tells the user instead of heating or dispatching. That is distinct
     * from unload_filament(), which may still mean something else on the same
     * backend (a tool changer's unload is an unmount, and stays available as one).
     * A discovery-dependent answer, so a virtual rather than a BackendTraits field.
     */
    [[nodiscard]] virtual bool unload_is_manual() const {
        return false;
    }

    /**
     * @brief Whether the backend assigns one spool per tool (tool-changer model).
     *
     * Drives the auto-assign-active-spool-to-tool path and the runout-guidance
     * routing: tool changers have one extruder per slot with no shared hub, so a
     * runout cannot be auto-resolved by swapping spools. It is the
     * is_tool_changer(get_type()) classification.
     *
     * @return true if each tool owns its own spool assignment
     */
    [[nodiscard]] bool supports_per_tool_spool_assignment() const {
        return is_tool_changer(get_type());
    }

#ifdef HELIX_ENABLE_MOCKS
    /**
     * @brief This backend as an AmsBackendMock, or nullptr if it is not one
     *
     * The mock-to-mock wiring in MoonrakerManager needs the mock's simulator
     * hook, which is not part of the AmsBackend contract. This is the RTTI-free
     * substitute for a `dynamic_cast<AmsBackendMock*>`: the firmware builds
     * -fno-rtti, and the desktop build must not diverge.
     * Compiled out entirely when mocks are disabled.
     *
     * @return `this` on AmsBackendMock, nullptr on every production backend
     */
    [[nodiscard]] virtual AmsBackendMock* as_mock() {
        return nullptr;
    }
#endif

    /**
     * @brief Whether this backend must emit firmware-native config gcode BEFORE
     *        PRINT_START.
     *
     * Backends that answer true have PrintStartController call
     * IPrintRouting::build_preprint_gcode() and send the result (synchronously gating the print
     * start) before the print begins. Default false — every backend takes the
     * unchanged synchronous start path. Snapmaker U1 overrides it true: its
     * firmware errors if SET_PRINT_USED_EXTRUDERS / SET_PRINT_EXTRUDER_MAP arrive
     * mid-print, and the pre-send is always-on (even with no remap) to suppress a
     * spurious-feed runout. This is a backend capability, not a remap-strategy
     * proxy: the controller does not compare get_remap_strategy().
     *
     * @return true if a pre-print send is required
     */
    [[nodiscard]] bool requires_preprint_send() const {
        return traits().requires_preprint_send;
    }

    /**
     * @brief Check if backend automatically heats extruder before loading
     *
     * Some backends (like AFC) use material-specific temperatures from their
     * configuration (e.g., default_material_temps in AFC.cfg) to preheat the
     * extruder before loading filament. This eliminates the need for the UI
     * to manage preheating.
     *
     * @return true if backend handles preheat automatically, false if UI should manage it
     */
    [[nodiscard]] bool supports_auto_heat_on_load() const {
        return traits().supports_auto_heat_on_load;
    }

    /**
     * @brief Whether this backend's unload_filament() needs no preheat from the UI
     *
     * The unload counterpart of supports_auto_heat_on_load(): the command the
     * backend sends heats the hotend itself, or moves no filament through it.
     * Each backend sets it from what its own unload command does. Ask
     * unload_heats_hotend() for a particular unload.
     */
    [[nodiscard]] bool supports_auto_heat_on_unload() const {
        return traits().supports_auto_heat_on_unload;
    }

    /**
     * @brief Whether unload_filament(@p slot_index) brings the hotend up itself
     *
     * Per call, because one backend can send a self-heating command for one
     * unload and a bare retract for another. True only where the heat is shown:
     * in the gcode we send for that unload (QIDI's M109), or in the documented
     * behaviour of the firmware command we send on that path (AFC TOOL_UNLOAD,
     * the IFS toolhead unload, the U1's AUTO_FEEDING unload), cited where the
     * backend sets it. A wrong true runs a cold extrude; a wrong false costs a
     * second wait. Defaults to the trait.
     */
    [[nodiscard]] virtual bool unload_heats_hotend(int slot_index) const {
        (void)slot_index;
        return supports_auto_heat_on_unload();
    }

    /**
     * @brief Whether the UI's optimistic action must outlive this backend's IDLE
     *
     * True for a backend that publishes nothing between the user starting a
     * load or unload and its firmware starting it: no action at dispatch and
     * none through the UI preheat. The sidebar then holds its action
     * (AmsState::hold_optimistic_action) until the backend reports one, errors,
     * or the hold's budget runs out. A backend that sets its own action at
     * dispatch, or projects it from a phase model, leaves this false.
     */
    [[nodiscard]] bool holds_optimistic_action() const {
        return traits().holds_optimistic_action;
    }

    /**
     * @brief The UI started a load or unload it sends after its preheat
     *
     * Called before the preheat when holds_optimistic_action() is true. A fault
     * the backend latched before now is what the user is retrying past, so it
     * must neither end the held action nor raise again while the nozzle heats.
     * Default: nothing.
     */
    virtual void note_operation_pending() {}

    /**
     * @brief The operation note_operation_pending() announced will not run
     *
     * Its preheat was canceled or failed, or the backend refused it. A fault
     * set aside for it stands again. Default: nothing.
     */
    virtual void note_operation_abandoned() {}

    /**
     * @brief Whether the last operation's failure reached the user from the firmware
     *
     * True from a failure the firmware raised as its own coded fault, which
     * GcodeErrorRouter shows decoded, until the next operation starts. A
     * fallback error dialog for it would say less, a second time. Default: false.
     */
    [[nodiscard]] virtual bool failure_reported_by_firmware() const {
        return false;
    }

    /**
     * @brief Whether an unload here is always a whole operation, never the
     *        first half of a swap
     *
     * A swap pulls one lane out of a shared toolhead and pushes another in, so
     * an UNLOADING seen from IDLE with filament loaded usually starts one. On a
     * machine where every lane has its own toolhead and the firmware runs load
     * and unload as separate commands, nothing follows an unload, and the step
     * bar must show the unload's own steps. A tool changer's dock is UNLOADING
     * too, but its pick follows as one swap, so it leaves this false.
     */
    [[nodiscard]] bool unloads_stand_alone() const {
        return traits().unloads_stand_alone;
    }

    /// Whether this backend's firmware reports a Spoolman spool id per slot
    /// while a spool is loaded (AFC and Happy Hare publish spool_id in their
    /// status).
    [[nodiscard]] bool printer_reports_spool_ids() const {
        return traits().printer_reports_spool_ids;
    }

    /// Whether the firmware's own state is the authority for a lane's material
    /// and colour, so a linked spool never overrides them. The editor shows what
    /// the lane holds and names the spool when the two disagree.
    [[nodiscard]] bool firmware_owns_lane_identity() const {
        return traits().firmware_owns_lane_identity;
    }

    /// Whether HelixScreen's lane record is the only identity a lane has: the
    /// firmware holds no spool for it, so "Keep Spool Info on Eject" decides
    /// whether the record keeps its identity when the lane empties (its
    /// `loaded` turns false either way), and the setting is shown.
    [[nodiscard]] virtual bool lane_record_is_only_identity() const {
        return false;
    }

    /// The lane record's half of a lane emptying, on a backend whose record is
    /// the lane's only identity: `loaded` turns false, and the identity stays
    /// when @p keep_identity, else goes. Default does nothing.
    virtual void lane_emptied(int slot_index, bool keep_identity) {
        (void)slot_index;
        (void)keep_identity;
    }

    /// The registry spools this backend took off its lanes by itself since the last call,
    /// lane index to the registry's id: the filament was ejected, ran out or was replaced,
    /// so no edit says the spool left.
    [[nodiscard]] std::map<int, int> take_dropped_local_links() {
        std::lock_guard<std::mutex> lock(dropped_local_links_mutex_);
        return std::exchange(dropped_local_links_, {});
    }

  protected:
    /// Keep for take_dropped_local_links() that @p slot_index held registry spool
    /// @p spool_id. Safe under the backend's own lock.
    void note_dropped_local_link(int slot_index, int spool_id) {
        std::lock_guard<std::mutex> lock(dropped_local_links_mutex_);
        dropped_local_links_[slot_index] = spool_id;
    }

    /**
     * @brief Send this backend's tool-mapping verb.
     *
     * The backend half of set_tool_mapping(). Reached only through that
     * wrapper, which records the assignment as the user's own before returning.
     */
    virtual AmsError set_tool_mapping_impl(int tool_number, int slot_index) = 0;

    /// Lay this lane's resolved identity, presence and weights onto @p slot.
    ///
    /// The lane source model is the authority on what a lane shows, so this is
    /// where a backend hands its freshly parsed SlotInfo over to it. The fields
    /// SlotInfo carries that the resolver does not own - tool mapping, extruder
    /// name, endless-spool group, error, environment, remaining length, temps,
    /// indices - are left exactly as the backend set them.
    ///
    /// Only what a source actually observed is written, so a lane nothing has
    /// been filed against leaves @p slot exactly as the backend built it, and
    /// so does any single field no source speaks to.
    ///
    /// @warning **The caller must already hold the backend's own mutex_.** This
    ///          performs no I/O and never calls back into a backend, so a lock
    ///          inversion is not reachable through it; the precondition is the
    ///          one that guards the SlotInfo being written.
    void apply_resolved_lane(SlotInfo& slot, int slot_index);

  public:
    /**
     * @brief Whether this backend unloads the toolhead automatically after a print
     *
     * Some filament systems (e.g. AD5X IFS) retract filament out of the extruder
     * at end-of-print by default, so an empty toolhead between jobs is the normal
     * resting state. For these backends, a runout-sensor reading "no filament" at
     * print-start is expected, not a warning condition, and the pre-print
     * filament-missing modal should be suppressed.
     *
     * @return true if the backend is expected to leave the toolhead empty between
     *         prints, false otherwise
     */
    [[nodiscard]] virtual bool auto_unloads_after_print() const {
        return false;
    }

    /**
     * @brief Whether this backend feeds filament to the nozzle as part of resume
     *
     * True when this backend feeds filament to the nozzle as part of resume (e.g.
     * Snapmaker U1: Resume runs AUTO_FEEDING then RESUME). Drives the runout dialog:
     * such backends present Resume as the primary action and demote manual
     * Load/Unload/Purge to a secondary row, because Resume alone recovers a runout.
     * Backends without this (basic runout sensors, most MMUs) need a manual Load
     * before resume, so they keep Load prominent. Default false (conservative).
     * Speaks for the whole backend; IRunoutReload answers for one head.
     */
    [[nodiscard]] bool recovers_filament_on_resume() const {
        return traits().recovers_filament_on_resume;
    }

    /**
     * @brief Check if backend provides per-unit environment sensors (temp/humidity)
     *
     * CFS units have built-in temperature and humidity sensors. Other backends
     * (Happy Hare, ACE, AFC, Tool Changers) do not.
     *
     * @return true if backend provides environment sensor data per unit
     */
    [[nodiscard]] bool has_environment_sensors() const {
        return traits().has_environment_sensors;
    }

    /**
     * @brief Get the list of material strings this backend's firmware will accept.
     *
     * Returns std::nullopt if the backend accepts any material string
     * (default for AFC, Happy Hare, ACE, CFS — firmware treats material as
     * a free-form label).
     *
     * Returns a non-empty vector when firmware validates the string against
     * a fixed list (e.g., AD5X IFS rejects anything outside its 7-item set).
     * The spool editor offers only these (helix::printer::type_allowed()), and
     * the backend normalizes outgoing values to them. An empty vector is
     * treated the same as nullopt (no restriction).
     */
    [[nodiscard]] virtual std::optional<std::vector<std::string>> get_supported_materials() const {
        return std::nullopt;
    }

    /**
     * @brief Firmware-specific name aliases layered between exact match and
     *        compat_group fallback inside normalize_material().
     *
     * Each entry maps an alternate spelling (case-insensitive) to a whitelist
     * entry. Use when the shared filament database groups variants differently
     * than the firmware does. Example: AD5X IFS treats SILK as distinct from
     * PLA, but "Silk PLA" has compat_group "PLA" in the shared DB, so without
     * an alias it would normalize to "PLA" instead of "SILK".
     *
     * Returned pairs: {alias, whitelist_target}. Targets should themselves be
     * present in get_supported_materials(); if not, normalize_material() will
     * still return them (caller beware).
     *
     * @return Vector of (alias -> target) pairs. Empty by default.
     */
    [[nodiscard]] virtual std::vector<std::pair<std::string, std::string>>
    get_material_aliases() const {
        return {};
    }

    /**
     * @brief Normalize an arbitrary material string to one the firmware will accept.
     *
     * Called before sending material to firmware. Pipeline:
     *   1. If get_supported_materials() returns nullopt/empty -> return input unchanged.
     *   2. Case-insensitive exact match against whitelist -> return whitelist entry.
     *   3. Case-insensitive match against get_material_aliases() -> return mapped target.
     *   4. Look up input via filament::find_material() -> get compat_group -> find
     *      first whitelist entry whose compat_group matches -> return it.
     *   5. Fallback: return first whitelist entry (safest default, usually PLA).
     *
     * Backends that need more than alias mapping can override this method.
     *
     * @param material Input material string (may be empty)
     * @return Normalized string safe to send to firmware
     */
    [[nodiscard]] virtual std::string normalize_material(const std::string& material) const;
    /// normalize_material() against @p supported, for a caller that holds the backend's lock.
    [[nodiscard]] std::string
    normalize_material_to(const std::string& material,
                          const std::optional<std::vector<std::string>>& supported) const;

    // Discovery Configuration (Optional - default implementations are no-ops)

    /**
     * @brief Hand the backend the discovery snapshot its printer reported
     *
     * Called before start() with the same PrinterDiscovery that selected this
     * backend. Backends take discovery-derived configuration here rather than
     * reading the global PrinterState during start()/on_started(): application
     * startup builds and starts AMS backends before that global is published,
     * so a global read is stale on first connect.
     *
     * @param discovery Hardware snapshot this backend's printer reported
     */
    virtual void set_discovery(const helix::PrinterDiscovery& discovery) {
        (void)discovery;
    }

    // Mock Support

    /**
     * @brief Set callback for gcode response injection
     *
     * Used by mock backends to simulate Klipper gcode responses.
     * Default implementation is a no-op for real backends.
     *
     * @param callback Function that receives gcode response lines
     */
    virtual void set_gcode_response_callback(std::function<void(const std::string&)>) {}

    // Sensor Ownership

    /**
     * @brief Whether the backend of @p type owns the filament sensor @p bare_name.
     *
     * Replaces the former switch(AmsType) in PrinterHardware::is_ams_sensor that
     * mapped each backend's conventionally-named (keyword-free) filament sensors.
     * Each backend that owns named sensors implements a static
     * owns_filament_sensor(bare, discovery); this dispatcher routes by type so a
     * new backend declares its patterns in its own translation unit instead of
     * editing printer_hardware.cpp (#1054).
     *
     * Static rather than virtual because the callers (hardware validation,
     * sensor settings, wizard sensor select) run during discovery — before any
     * AmsBackend instance exists, and create() returns nullptr for real
     * backends without a live API/client. The recognition is pure name/discovery
     * pattern matching with no per-instance state, so it needs no backend object.
     *
     * Keyword-bearing sensor names (mmu_*, afc_*, lane*, gate*, ...) are handled
     * by the type-independent keyword paths (sensor_name_names_filament_system()
     * and PrinterHardware's generic keywords) and are NOT this method's concern.
     *
     * @param type      Detected AMS/MMU backend type
     * @param bare_name Sensor name with the Klipper object-type prefix stripped
     * @param discovery Current printer discovery (provides AFC lane/buffer names)
     * @return true if the backend of @p type claims this sensor name
     */
    static bool sensor_belongs_to_backend(AmsType type, const std::string& bare_name,
                                          const helix::PrinterDiscovery& discovery);

    /**
     * @brief Whether @p lower_name carries a filament system's own keyword.
     *
     * Type-independent: a sensor named for a system's hardware ("ercf_gate",
     * "afc_hub") is that system's even when the system itself was not
     * detected. Each backend lists its keywords (kSensorNameKeywords) in its
     * own header; this asks every one of them.
     *
     * @param lower_name Sensor name, lowercased
     */
    static bool sensor_name_names_filament_system(std::string_view lower_name);

    /**
     * @brief The private namespaces a backend keeps its lane records in when its
     * firmware owns lane_data.
     *
     * A backend of that kind keeps the bypass spool's record there too, so once
     * its filament system is gone the record is left where AmsState, the
     * keeper on a printer without one, never reads.
     */
    [[nodiscard]] static std::vector<std::string> private_lane_record_namespaces();

    /**
     * @brief Every Klipper status object the filament systems in @p hw need pushed.
     *
     * Merges each backend's own `required_status_objects`; each decides whether it
     * applies to @p hw, so the subscription builder never names a vendor. Values are
     * the field allowlist for the object, or null for the whole object. Like
     * sensor_belongs_to_backend() it is static: discovery runs before any backend
     * instance exists.
     */
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    // Factory Method

    /**
     * @brief Create appropriate backend for detected AMS type with dependencies
     *
     * Factory method that creates the correct backend implementation:
     * - HAPPY_HARE: AmsBackendHappyHare (requires api and client)
     * - AFC: AmsBackendAfc (requires api and client)
     * - NONE: nullptr (no AMS detected)
     *
     * In mock mode (RuntimeConfig::should_mock_ams()), returns AmsBackendMock.
     *
     * @param detected_type The detected AMS type from printer discovery
     * @param api Pointer to IMoonrakerAPI for sending commands
     * @param client Pointer to helix::IMoonrakerClient for subscriptions
     * @param hw The discovered hardware, for a type whose backend has variants
     *        told apart by what else the printer carries. Null builds the
     *        type's base backend.
     * @return Unique pointer to backend instance, or nullptr if type is NONE
     */
    static std::unique_ptr<AmsBackend> create(AmsType detected_type, IMoonrakerAPI* api,
                                              helix::IMoonrakerClient* client,
                                              const helix::PrinterDiscovery* hw = nullptr);

    /**
     * @brief Create mock backend for testing
     *
     * Creates a mock backend regardless of actual printer state.
     * Used when --test flag is passed or for development.
     *
     * @param slot_count Number of simulated slots (default 4)
     * @return Unique pointer to mock backend instance
     */
    static std::unique_ptr<AmsBackend> create_mock(int slot_count = 4);

    /**
     * @brief Load the state filament backends keep across sessions
     *
     * Process-scoped and independent of which backend this printer runs: a
     * backend reads it when it is constructed, and a printer switch keeps it.
     * Call once at startup, before any backend is created; a backend built
     * before this treats every remembered fact as unknown.
     *
     * @param config_dir Writable directory the state is persisted under
     */
    static void init_persistent_state(const std::string& config_dir);

    /// Release what init_persistent_state() loaded, at process exit.
    static void shutdown_persistent_state();

  private:
    /// Tool -> slot aimed from our UI, for as long as this backend lives.
    /// tool_mapping_origin() reads an entry as the user's answer only while the
    /// live routing still agrees with it, so a table that moves on stops being
    /// vouched for by a choice it no longer reflects.
    /// Innermost: nothing else is locked under it.
    std::mutex dropped_local_links_mutex_;
    std::map<int, int> dropped_local_links_;

    mutable std::mutex authored_mappings_mutex_;
    std::map<int, int> authored_mappings_;
};

/// User-facing reason for an eligibility refusal. Returns "" for Eligible.
/// English only here; callers wrap with lv_tr() at the use site.
const char* filament_op_eligibility_reason(AmsBackend::FilamentOpEligibility e);

} // namespace helix
