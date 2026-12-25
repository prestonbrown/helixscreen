// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_backend.h"
#include "ams_backend_registry.h"
#include "ams_path_sensors.h"
#include "ams_runout_grace.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "ams_unclaimed_toolhead.h"
#include "async_lifetime_guard.h"
#include "buffer_reading.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "filament_consumption_tracker.h"
#include "filament_mapper.h"
#include "filament_sensor_types.h"
#include "filament_slot_override_store.h"
#include "lvgl/lvgl.h"
#include "moonraker_error.h"
#include "subject_managed_panel.h"
#include "tag_spool_link.h"
#include "tag_spool_pairing.h"

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Forward declarations
struct SpoolInfo; // NAMESPACE_OK: forward declaration of spoolman_types.h's global type

namespace helix {
class IMoonrakerAPI;
class IMoonrakerClient;
} // namespace helix

namespace helix {
class PrinterDiscovery;
}

/**
 * @file ams_state.h
 * @brief LVGL reactive state management for AMS UI binding
 *
 * Provides LVGL subjects that automatically update bound XML widgets
 * when AMS state changes. Bridges the AmsBackend to the UI layer.
 *
 * Usage:
 * 1. Call init_subjects() BEFORE creating XML components
 * 2. Call set_backend() to connect to an AMS backend
 * 3. Subjects auto-update when backend emits events
 *
 * Thread Safety:
 * Main thread only, checked, except where a method says otherwise. The
 * exceptions answer from state with its own guard: the backend registry
 * (primary_type, primary_traits, any_filament_batch_in_flight; get_backend
 * returns a raw pointer and is main-thread only),
 * RunoutGrace (the unload grace and per-slot unload stamps), the action and
 * step-operation atomics, and the setters that marshal themselves to the main
 * thread (set_pending_target_slot, set_active_tool_port_present). An off-main
 * call aborts under strict UI checks (unit tests, --test) and otherwise logs
 * and files an "ams_off_main" anomaly once.
 */
/**
 * @brief Does a pre-print-send backend's SEED follow the persisted auto-color
 *        preference? NO - settled at false by hardware, not merely held.
 *        Verified on a real U1; see VERDICT below before reopening this.
 *
 * The Snapmaker U1 carries a user's tool->lane pick only through its
 * firmware-native pre-print send, so helix::printer::can_remap() correctly
 * reports that it CAN honor one. Letting that decide the seed as well
 * changes what the U1 does with a file the user never remapped: today it always
 * color-matches, and following the setting seeds positionally instead, because
 * the persisted default is false. Positional means every tool keeps the head the
 * firmware would route it to anyway, which on a tool changer is the slicer's own
 * intent.
 *
 * Positional does NOT mean an empty wire. FilamentMapper::identity_filtered_remap()
 * drops identity entries, but the U1 pre-print builder still emits the full used-
 * extruder map, so a positional seed goes out as an explicit identity
 * (SET_PRINT_EXTRUDER_MAP 0->0, 2->2). Measured, not inferred.
 *
 * Positional is also only correct because use_current_assignments() pairs each
 * tool with its own default head. Pairing by position in the used-tool list
 * would silently remap any file using a SPARSE tool set - T0+T2 would send T2
 * to lane 1, a lane the user never chose; a test pins that.
 *
 * HARDWARE VERIFICATION - Snapmaker U1, 2026-08-27, calicat_PLA_37m55s.gcode
 * (T0 red 7.94g body / T2 black 2.63g tail; lanes loaded slot 0 BLACK, slot 1
 * off-white, slot 2 RED, i.e. inverted relative to the file). Same file and
 * printer, both settings, no user pick:
 *
 *   false (shipped)  picker T0->slot 3, T2->slot 1;  wire MAP 0->2, 2->0
 *                    color match; prints body RED / tail BLACK.
 *   true  (flipped)  picker T0->slot 1, T2->slot 3;  wire MAP 0->0, 2->2
 *                    positional; observed toolhead.extruder alternating
 *                    extruder <-> extruder2 across layers 2-6, i.e. T0 from head
 *                    0 and T2 from head 2; prints body BLACK / tail RED.
 *
 * VERDICT: do NOT flip. The flip works mechanically, but positional honors the
 * file's TOOL NUMBERS, so on any printer whose lanes are not loaded in tool
 * order the print no longer matches the slice - here the desired red body /
 * black tail became a black body with a red tail. Color matching is what makes
 * a print come out as sliced regardless of which lane holds what, and that is
 * what a user wants from a default. Positional was assumed to be "the slicer's
 * own intent"; on a tool changer with freely-loaded lanes it is not.
 *
 * This is a structural result, not a tuning problem, so it will not change with
 * a better test file: the only way to get sliced colors AND have the setting
 * drive the seed is to flip this AND default auto_color_map to true, which is a
 * larger change that buys nothing over leaving this false.
 *
 * IF YOU EVER DO FLIP IT: set this to true. Nothing else changes - the positional path, the
 * shared predicate and the picker are in place and hardware-exercised; this
 * constant only decides whether the seed consults the setting or pins to
 * auto-match. tests/unit/test_effective_auto_match.cpp has a static_assert that
 * fires when it flips, naming the case to invert.
 *
 * Does NOT gate PrintStartController::should_warn_remap_unsupported(), which has
 * always counted the pre-print route and must keep doing so - gating it there
 * would resurrect a false "remap not supported" toast on the U1.
 */
namespace helix {
inline constexpr bool kPreprintSeedFollowsUserSetting = false;

/// Who made a slot edit: the user in HelixScreen, or anything else (a tag, an
/// import, a sync with Spoolman's active spool). Registry is the printer's own spool
/// registry, which already knows which spool the lane holds and is not told again.
enum class SlotEditOrigin { Automatic, User, Registry };

/**
 * @brief A printer's own tool map, held while a print's remap is still on it.
 *
 * Taken when print start writes a remap into a backend's mapping table, and
 * held until the restore that puts it back is confirmed. Until then the
 * backend's live table is the PRINT's map, not the printer's: seeds, the next
 * print's snapshot and every restore read this instead
 * (prestonbrown/helixscreen#1859).
 */
struct PendingToolMapRestore {
    /// 0 (the filament system) while a record is held, -1 when none is.
    /// pending_remap.json stores it, and an entry without 0 there is no record.
    int backend_index = -1;
    AmsType backend_type = AmsType::NONE;
    std::vector<int> mapping; ///< tool -> slot before the remap; -1 = tool was unmapped

    /// Bumped each time a print start takes or keeps this record, so a retry
    /// armed for an earlier print can tell it no longer owns the printer's map.
    uint64_t epoch = 0;

    /// True once a print has started with this record still pending. An entry
    /// whose lane is still unreported at that print's restore is let go.
    bool outlived_a_print = false;

    [[nodiscard]] bool empty() const {
        return mapping.empty() || backend_index < 0;
    }

    /// Whether a backend of @p type is the one this map was taken from. NONE
    /// means the type was never recorded, which any backend matches.
    [[nodiscard]] bool matches_type(AmsType type) const {
        return backend_type == AmsType::NONE || backend_type == type;
    }
};

class AmsState {
  public:
    /**
     * @brief Maximum number of slots supported for per-slot subjects
     *
     * Per-slot subjects (color, status) are allocated statically.
     * Systems with more slots will only have subjects for the first kMaxSlots.
     */
    static constexpr int kMaxSlots = kAmsMaxSlots;
    /// Bytes held per slot-name subject, NUL included. Names longer than a
    /// card can show are cut on a codepoint boundary; the label ellipsizes.
    static constexpr size_t kSlotNameBufSize = 64;

    /**
     * @brief Maximum number of AMS units supported for per-unit subjects
     *
     * Per-unit subjects (temperature, humidity, environment indicator) are
     * allocated statically, one set per unit, and registered under
     * ams_unit_<i>_* / ams_env_ind_<i>_* names. The cap is kAmsMaxUnits, the same
     * constant that bounds the AMS system-path canvas, so every unit the path
     * shows also has a badge to bind.
     *
     * A unit past the cap still gets a card; its environment indicator binds the
     * always-off placeholders below instead of names nothing registered — see
     * env_indicator_subject_names().
     */
    static constexpr int kMaxUnits = kAmsMaxUnits;

    /// Always-0 int subject bound by unit cards past kMaxUnits. Keeps the
    /// environment badge hidden rather than naming a subject that does not exist
    /// (which the XML parser reports once per binding, seven times per card).
    static constexpr const char* kEnvIndOffFlagSubject = "ams_env_ind_off_flag";

    /// Always-empty string subject, same purpose as kEnvIndOffFlagSubject.
    static constexpr const char* kEnvIndOffTextSubject = "ams_env_ind_off_text";

    /// Fully-expanded XML subject names for one unit card's environment indicator
    /// (the seven type="subject" props of ams_unit_card / ams_environment_indicator).
    struct EnvIndicatorSubjectNames {
        std::string temp_text;
        std::string humidity_text;
        std::string humidity;
        std::string humidity_status;
        std::string humidity_visible;
        std::string visible;
        std::string drying_active;
        std::string drying_text;
    };

    /**
     * @brief Subject names a unit card binds its environment indicator to
     * @param unit_index 0-based unit index; may exceed kMaxUnits
     * @return Names guaranteed to be registered once init_subjects() has run
     *
     * Units below the cap get their own ams_env_ind_<i>_* set. Anything at or
     * past it has no per-unit subjects, so it gets the always-off placeholders:
     * the card renders with its badge hidden, which beats both binding names
     * that do not exist and showing unit 0's readings under another unit's name.
     */
    [[nodiscard]] static EnvIndicatorSubjectNames env_indicator_subject_names(int unit_index);

    /// The int subject a unit card binds to say its unit is absent (1) - an
    /// address gap held for a box that is not on the bus. Past kMaxUnits it is
    /// the always-0 placeholder.
    [[nodiscard]] static std::string unit_absent_subject_name(int unit_index);
    /// Subject holding 1 while the unit's logo is full-color art (0: a tinted mono mark);
    /// the always-0 placeholder for units past kMaxUnits.
    [[nodiscard]] static std::string unit_logo_color_subject_name(int unit_index);

    /// The int subject that says a present unit is disconnected (1): on the bus
    /// map but reported offline (AmsUnit::connected false). An absent unit is
    /// 0 here; it has its own subject. Past kMaxUnits, the always-0 placeholder.
    [[nodiscard]] static std::string unit_disconnected_subject_name(int unit_index);

    /// Name the unit a per-unit view is showing (-1: none), so
    /// `ams_viewed_unit_disconnected` describes it. Works for any unit index,
    /// not only those below kMaxUnits. Main thread only.
    void set_viewed_unit(int unit_index);
    /// The unit set_viewed_unit() last named, or -1.
    [[nodiscard]] int viewed_unit() const {
        return viewed_unit_;
    }

    /// @name Unit paging
    /// What the overview's unit view shows: which page of how many, and the unit on it.
    /// Published for its XML as ams_unit_view_active (1 while the unit view is on screen),
    /// ams_page_count, ams_page_current (0-based), ams_page_has_prev / ams_page_has_next
    /// (1 only when a neighboring page exists), ams_page_unit_name, ams_page_unit_logo and
    /// ams_page_has_logo (1 while the shown unit has a logo; XML hides the image on 0) and
    /// ams_page_unit_logo_color (1 when that logo is full-color art, 0 for a tinted mono mark).
    /// Main thread only.
    /// @{
    /// @p current is clamped into [0, count - 1]; with no pages everything reads 0.
    void set_unit_page(int count, int current);
    /// The shown unit's display name and logo image path (null or empty: no logo).
    void set_unit_page_header(const std::string& name, const char* logo_path,
                              bool logo_is_color = false);
    /// Whether the overview shows its unit view instead of its unit cards.
    void set_unit_view_active(bool active);
    lv_subject_t* get_ams_unit_view_active_subject() {
        return &ams_unit_view_active_;
    }
    lv_subject_t* get_ams_page_count_subject() {
        return &ams_page_count_;
    }
    lv_subject_t* get_ams_page_current_subject() {
        return &ams_page_current_;
    }
    lv_subject_t* get_ams_page_has_prev_subject() {
        return &ams_page_has_prev_;
    }
    lv_subject_t* get_ams_page_has_next_subject() {
        return &ams_page_has_next_;
    }
    lv_subject_t* get_ams_page_unit_name_subject() {
        return &ams_page_unit_name_;
    }
    lv_subject_t* get_ams_page_has_logo_subject() {
        return &ams_page_has_logo_;
    }
    lv_subject_t* get_ams_page_unit_logo_color_subject() {
        return &ams_page_unit_logo_color_;
    }
    /// @}

    /// @name Dryer Constants
    /// @{
    static constexpr int DEFAULT_DRYER_TEMP_C = 55;        ///< Default dryer temp (PETG)
    static constexpr int DEFAULT_DRYER_DURATION_MIN = 240; ///< Default duration (4 hours)
    static constexpr int kMinDryerTempC = 35;              ///< Minimum dryer temperature
    static constexpr int kMaxDryerTempC = 70;              ///< Maximum dryer temperature
    static constexpr int kMinDryerDurationMin = 30;        ///< Minimum duration (30 min)
    static constexpr int kMaxDryerDurationMin = 720;       ///< Maximum duration (12 hours)
    static constexpr int kDryerTempStepC = 5;              ///< Temperature adjustment step
    static constexpr int kDryerDurationStepMin = 30;       ///< Duration adjustment step
    /// @}

    static AmsState& instance();

    /**
     * @brief Map AMS system/type name to logo image path
     *
     * Maps both generic firmware names (Happy Hare, AFC) and specific hardware
     * names (ERCF, Box Turtle, etc.) to their logo assets. Performs case-insensitive
     * matching and strips common suffixes like " (mock)".
     *
     * @param type_name System or type name (e.g., "AFC", "Happy Hare", "ERCF")
     * @return Logo asset path or nullptr if no matching logo
     */
    static const char* get_logo_path(const std::string& type_name);

    /// get_logo_path() with the art's drawing mode.
    static LogoArt get_logo(const std::string& type_name);
    /// A unit's logo: its own name first, then the system's type name.
    static LogoArt get_unit_logo(const AmsUnit& unit, const AmsSystemInfo& info);

    // Non-copyable, non-movable singleton
    AmsState(const AmsState&) = delete;
    AmsState& operator=(const AmsState&) = delete;

    /**
     * @brief Initialize all LVGL subjects
     *
     * MUST be called BEFORE creating XML components that bind to these subjects.
     * Can be called multiple times safely - re-entry rebinds the print-state
     * observer and, when register_xml is true, re-publishes the XML names.
     *
     * @param register_xml If true, registers subjects with LVGL XML system (default).
     *
     * Pass true. A call with register_xml=false brings this process-wide
     * singleton up WITHOUT publishing the `ams_*` XML names, and they stay
     * absent until a later init_subjects(true) re-enters and publishes them -
     * a test that never re-enters sees lv_xml_get_subject() answer null and
     * every XML binding on an `ams_*` name resolves to nothing instead of
     * failing. A test that binds only through the C++ accessors still costs
     * nothing by publishing - XML subjects live in one global scope in the
     * test build either way. Enforced by lint_ams_state_published in
     * scripts/code_lint.sh.
     */
    void init_subjects(bool register_xml = true);

    /**
     * @brief Deinitialize subjects for clean shutdown
     *
     * Must be called before lv_deinit() to prevent observer corruption.
     * Disconnects all observers from subjects.
     */
    void deinit_subjects();

    /// False between deinit_subjects() and the next init_subjects(): the subjects
    /// still read as their old type, and an observer attached then is orphaned by
    /// the next init.
    bool are_subjects_initialized() const {
        return initialized_;
    }

    /**
     * @brief Create and start the printer's filament backend from discovery
     *
     * Called after Moonraker discovery completes. Discovery names at most one
     * filament system (FILAMENT_MANAGEMENT.md § "One Filament System per
     * Printer"); this creates its backend, registers it, starts it and syncs.
     * Does nothing when no system is detected, in mock mode, or when a backend
     * is already registered.
     *
     * @param hardware Discovered printer hardware
     * @param api IMoonrakerAPI instance for making API calls
     * @param client helix::IMoonrakerClient instance for WebSocket communication
     */
    void init_backend_from_hardware(const helix::PrinterDiscovery& hardware, IMoonrakerAPI* api,
                                    helix::IMoonrakerClient* client);

    /**
     * @brief Set the AMS backend
     *
     * Connects to the backend and starts receiving state updates.
     * Automatically registers event callback to sync state.
     *
     * @param backend Backend instance (ownership transferred)
     */
    void set_backend(std::unique_ptr<AmsBackend> backend);

    /**
     * @brief The printer's filament backend
     *
     * A printer has one filament system, so AmsState holds one backend.
     * Main thread only: clear_backends() frees it.
     * @return nullptr when none is registered
     */
    [[nodiscard]] AmsBackend* get_backend() const;

    /// Whether a filament system holds the filament now in the toolhead, rather than a
    /// spool fed by hand or through a bypass. Main thread only.
    [[nodiscard]] bool lane_seated() const;

    /**
     * @brief The lane of the primary backend, other than @p except, linked to the spool
     * @p link names (Spoolman or registry); -1 when none is, or @p link names none.
     * Main thread only.
     */
    [[nodiscard]] int lane_holding_spool(const LinkedSpool& link, int except) const;

    /**
     * @brief A number that changes whenever the set of backends does
     *
     * Bumped by every add_backend() and clear_backends() (so set_backend()
     * too). Work that names a lane by index and finishes later (an Undo) keeps
     * it to tell whether the index still names a lane of the same printer; a
     * backend's address cannot, since the next one may be allocated there.
     * Main thread only.
     */
    [[nodiscard]] uint64_t backend_generation() const {
        return backend_generation_;
    }

    /**
     * @brief Why the primary backend's standing fault happened
     *
     * The newest standing_fault_cause() seen while the fault stands (the action
     * is ERROR or the backend reports current_error()), held while the rule
     * answers empty: a `!!` line ages out of its window long before a fault is
     * answered. Empty when nothing explains it or no fault stands. As of the
     * last refresh_fault_cause(). Main thread only.
     */
    [[nodiscard]] const std::string& fault_cause() const {
        return fault_cause_;
    }

    /**
     * @brief The primary backend's current_error(), told by fault_cause()
     *
     * What every surface of a standing filament fault shows. Main thread only.
     * @return nullopt when the backend reports no fault, or there is no backend
     */
    [[nodiscard]] std::optional<ErrorEvent> standing_fault() const;

    /**
     * @brief One line saying what the filament system's standing fault is
     *
     * Asked fresh each call: the backend's standing_fault() (detail, else
     * title), else its live_fault_text() for the print's @p tools_used (empty: unknown). Never the
     * ERROR action, which can outlast the fault. A backend with neither (Happy Hare) answers
     * nullopt. Main thread only.
     */
    [[nodiscard]] std::optional<std::string>
    standing_fault_summary(const std::set<int>& tools_used = {}) const;

    /**
     * @brief standing_fault() when it is the fault @p shown describes
     *
     * The same fault: raised by the filament system (a source of its own, not
     * GENERIC, which other surfaces raise under) with the same source and code.
     * Its text can differ, since the standing copy may carry its cause or a
     * note the dialog was built without. Main thread only.
     */
    [[nodiscard]] std::optional<ErrorEvent> standing_fault_for(const ErrorEvent& shown) const;

    /**
     * @brief Bring fault_cause() up to the fault standing now
     *
     * AmsState's own observers do this; a reader whose observer on the same
     * subject can run first calls it before reading. Republishes the action
     * detail when the cause moves. Main thread only.
     */
    void refresh_fault_cause();

    /**
     * @brief Type of the primary backend. Safe off the main thread.
     *
     * For callers off the main thread: they cannot keep get_backend()'s pointer
     * past the lock, since clear_backends() frees it.
     * @return nullopt when no backend is registered
     */
    [[nodiscard]] std::optional<AmsType> primary_type() const;

    /**
     * @brief Bed Y the active backend's mounted hardware makes unprintable, mm
     *
     * Main thread only (follows get_backend()).
     * @return 0.0 when no backend is registered
     */
    [[nodiscard]] double printable_y_shrink_mm() const;

    /**
     * @brief Capability traits of the primary backend, by value. Safe off the main thread.
     *
     * The same guarantee as primary_type(): a copy taken under the registry lock, so
     * nothing it returns outlives clear_backends().
     * @return nullopt when no backend is registered
     */
    [[nodiscard]] std::optional<BackendTraits> primary_traits() const;

    /**
     * @brief Register @p backend without clearing first
     *
     * Stamps the backend's index (AmsBackend::backend_index()) from the
     * registration order. The first backend registered is the one get_backend()
     * returns, and AmsState guarantees nothing past it: a later one keeps its
     * index, its slot sinks and a place in the registry's any-backend queries,
     * but its events are dropped and no reader asks it. Production registers
     * one (init_backend_from_hardware(), set_backend()); set_backend() is the
     * clear-then-register form.
     * @param backend Backend instance (ownership transferred)
     * @return The index stamped onto the backend
     */
    int add_backend(std::unique_ptr<AmsBackend> backend);

    /**
     * @brief Whether any backend has a filament batch it dispatched and has not
     *        seen complete
     *
     * Safe off the main thread: the registry holds its lock across every
     * backend it asks, so no pointer outlives clear_backends().
     */
    [[nodiscard]] bool any_filament_batch_in_flight() const;

    /**
     * @brief Persist what the backends still owe the printer, then give every
     *        backend its AmsBackend::before_disconnect() turn
     *
     * Teardown calls it before the client disconnects. The consumption sinks
     * are unregistered here, which flushes their metered weight while the
     * client still reaches the printer the weight belongs to; clear_backends()
     * then finds none left to flush. The external spool's sink outlives the
     * backends, so it is flushed here and stays registered. Main thread.
     */
    void before_disconnect();

    /**
     * @brief Remove and stop all backends
     */
    void clear_backends();

    /**
     * @brief Flatten the backend's live AMS state into AvailableSlots.
     *
     * Reads the backend's system_info() and converts each
     * unit's slots into the LVGL-free helix::AvailableSlot abstraction
     * (mapping SlotStatus::EMPTY/UNKNOWN to is_empty, copying color/material,
     * unit/global indices, and current tool mapping).
     *
     * This is the canonical "live loaded-filament slot view" shared by the
     * FilamentMappingCard, the print detail view's backend-agnostic preflight
     * validation, and the print-start gate. It reads backend state directly,
     * independent of any UI/card visibility — the card's update() returns early
     * for non-editable backends (Snapmaker U1 / ACE), so its own cache is empty
     * for exactly those backends, but this accessor still reports their slots.
     *
     * A backend whose pre-print map can name the external spool
     * (IPrintRouting::print_map_reaches_external_spool()) also gets one entry
     * for it, last, at helix::ui::kExternalSpoolSlot.
     *
     * @return One AvailableSlot per slot, backend_index 0 (empty with no backend).
     */
    [[nodiscard]] std::vector<helix::AvailableSlot> collect_available_slots() const;

    /**
     * @brief The backend's system info, read once and shared by every reader
     *        until it changes.
     *
     * One slots_version bump wakes many observers. Each one reading
     * get_system_info() itself would copy the whole unit tree per bump; through
     * this they share a single read. The reading is dropped when the backend
     * raises an event, slots_version is bumped, or a backend is added or
     * cleared, and a sync replaces it with the sync's own read.
     *
     * The pointer owns an immutable copy, so it stays valid across any later
     * sync: a holder keeps the reading it was handed and never sees it change.
     *
     * Main thread only. Code about to act on a backend (start a load, clear a
     * fault) reads get_system_info() for the live answer instead.
     *
     * @return nullptr when no backend is registered
     */
    [[nodiscard]] std::shared_ptr<const AmsSystemInfo> system_info() const;

    /// The primary backend's firmware DEFAULT tool -> head map, for the mapper.
    /// Identity when no backend is present, which is also the majority shape.
    /// The routing an unremapped print runs with - see
    /// AmsBackend::firmware_default_routing() for when that is a live table.
    [[nodiscard]] helix::FirmwareRouting collect_firmware_routing() const;

    /// The tool map a print's remap displaced, while its restore is unconfirmed.
    /// Empty when the backend's table is the printer's own. Main thread only.
    [[nodiscard]] const helix::PendingToolMapRestore& pending_tool_map_restore() const;

    /// Record @p mapping as the backend's own map, displaced by a print's
    /// remap. Keeps the epoch counting up across records.
    void set_pending_tool_map_restore(AmsType backend_type, std::vector<int> mapping);

    /// Advance the record's epoch: a new print now owns it. Returns the new epoch.
    uint64_t claim_pending_tool_map_restore();

    /// Replace one tool's entry in the record, keeping its epoch. False when
    /// there is no record or @p tool is outside it.
    bool set_pending_tool_map_entry(int tool, int slot);

    /// Forget the record: its restore was confirmed, or it no longer describes
    /// this printer.
    void clear_pending_tool_map_restore();

    /**
     * @brief Whether ANY backend is currently feeding from its bypass / external
     *        spool instead of a slot.
     *
     * The companion to collect_available_slots(): bypass is deliberately not a
     * slot, so a tool fed from it can never be satisfied by that vector. Callers
     * that reason over slots must ask this before concluding a tool is unfed.
     *
     * Reads each backend's is_bypass_active() rather than testing
     * AmsSystemInfo::current_slot == -2. Those agree in principle, but
     * current_slot is written from many places during a status frame (the AFC
     * backend alone has nine writes after the one that sets -2, including the
     * deliberately unguarded mount-state derivation), whereas is_bypass_active()
     * returns the firmware's own bypass report. Only the latter is stable.
     */
    [[nodiscard]] bool any_bypass_active() const;

    /**
     * @brief Is any backend running a filament operation of this screen's own?
     *
     * A backend's running_step_operation(): a load or unload it sequences
     * itself, stage by stage, so it would keep sending moves into a print
     * started under it. A busy action alone (another client's swap, a macro
     * the firmware runs) is the printer's own business and the printer
     * queues behind it.
     */
    [[nodiscard]] bool any_operation_running_here() const;

    /**
     * @brief Does Moonraker's global active Spoolman spool describe the bypass?
     *
     * Spoolman models "active spool" as a single global value, but HelixScreen
     * has one bypass record plus N lanes, and an AMS slot edit sets the active
     * spool too (commit_slot_edit's link/unlink arms). So the active spool
     * identifies the bypass only when the bypass is the path actually in use —
     * or when there is no AMS at all and nothing else could own it.
     *
     * Both arms of Application's notify_active_spool_set handler must ask this
     * before writing the bypass record. Without it, assigning a spool to lane 3
     * overwrote the bypass with that lane's spool, and clearing lane 3 erased
     * the bypass record entirely (the unlink arm posts spool_id=0, and the
     * handler's clear arm took that at face value).
     */
    [[nodiscard]] bool active_spool_describes_bypass() const;

    /**
     * @brief Does auto (color+type) lane matching apply for the active backend?
     *
     * The other companion to collect_available_slots(): the toggle-aware flag
     * every surface that resolves tools to lanes must pass FilamentMapper. The
     * print detail view feeds it to effective_mappings() (swatches + the
     * pre-flight gate) and the print-status panel to effective_tool_colors()
     * (the gcode viewer's per-tool colors) — two views of one print, so they
     * have to answer it the same way or the swatches promise a lane the viewer
     * then colors from a different one.
     *
     * A backend that can carry out an explicit user tool->lane choice — by
     * EITHER route, a table it writes itself or a firmware-native pre-print send
     * (helix::printer::can_remap) — has a picker the user reaches,
     * and that picker carries the auto-color toggle. Its setting wins both ways.
     * A backend that can honor the choice by NEITHER route (ACE) has no picker,
     * so nothing can have flipped the persisted preference and the default
     * (FALSE) would force positional matching and pick the wrong lane; those
     * always auto-match.
     *
     * The predicate was once caps.editable alone, which put the Snapmaker U1 in
     * the second group. It reaches the same shared picker as everyone else, so
     * the toggle there was a control the user could move and AmsState ignored —
     * and pinning auto-match on meant color proximity rewrote the print's tool
     * routing with no way to decline.
     *
     * Asks the PRIMARY backend: the picker the user reaches reflects backend 0.
     */
    [[nodiscard]] bool effective_auto_match() const;

    /**
     * @brief Seed the tool -> slot mapping. THE one place this rule lives.
     *
     * Composes the three things this class already owns - the effective
     * auto-match predicate, the backend's firmware default routing, and the
     * caller's slot list - into FilamentMapper::effective_mappings(). Every
     * surface that shows or commits a mapping must come through here, or they
     * drift: before this existed the card, the modal and the print-select detail
     * view each re-assembled it, and two of them cleared firmware mappings
     * before colour matching while a third did not.
     *
     * On a strategy whose Print carries out no stored pick (GcodeRewrite,
     * None: helix::printer::print_carries_out_stored_pick()), every tool is
     * seeded on the head the firmware routes it to, with no colour match and no
     * free-lane guess, so the chips and every print-start gate judge the lane
     * Print really uses.
     *
     * @param slots pass the SAME list you display, so the seed and the picker
     *              cannot disagree about what is loaded.
     */
    [[nodiscard]] std::vector<helix::ToolMapping>
    seed_tool_mappings(const std::vector<helix::GcodeToolInfo>& tools,
                       const std::vector<helix::AvailableSlot>& slots) const;

    /// The lanes the mapping modal suggests, with the auto-colour answer supplied
    /// by the caller: the modal lets the user flip it live before committing.
    /// Colour matches and free-lane guesses are offered on every strategy, since
    /// the modal's apply carries them out (GcodeRewrite rewrites the job there and
    /// then). The two-argument form differs on a strategy whose Print carries out
    /// no stored pick (helix::printer::print_carries_out_stored_pick()): it seeds
    /// every tool on its routed head, the lane that Print really uses. Everything
    /// but the modal must use that form.
    [[nodiscard]] std::vector<helix::ToolMapping>
    seed_tool_mappings(const std::vector<helix::GcodeToolInfo>& tools,
                       const std::vector<helix::AvailableSlot>& slots, bool auto_color_map) const;

    /**
     * @brief Per-tool render colors for the print that is actually running:
     *        color(tool N) = the color of the lane that prints N.
     *
     * The single rule the live render uses, for any tool count. Resolves the
     * applied routing — the backend's get_tool_mapping(), falling back to
     * tool_to_slot_map for backends that publish no separate routing — and hands
     * it to FilamentMapper::routed_tool_colors(). AmsState owns the wiring
     * because it owns the backend and the lane snapshot; the routing source and
     * the color math each live in exactly one other place.
     *
     * @return Dense tool-indexed colors, or EMPTY when the backend has no
     *         routing opinion (notably: no print task configured, where a
     *         firmware default identity map would otherwise read as authoritative)
     *         or no lane knows a color. Callers must treat empty as "say
     *         nothing", never as "use grey".
     */
    [[nodiscard]] std::vector<uint32_t> routed_tool_colors() const;

    /// The lane that feeds a tool, and so holds its spool: a tool has no spool
    /// of its own.
    struct ToolLane {
        int slot = -1;
        SlotInfo info;
    };

    /**
     * @brief The lane feeding tool @p tool: the backend lane the tool is wired
     *        to (ToolInfo::backend_slot), else the primary backend's first lane
     *        whose mapped_tool names the tool. Nullopt when no lane feeds it.
     *        Main thread.
     */
    [[nodiscard]] std::optional<ToolLane> lane_feeding_tool(int tool) const;

    /**
     * @brief The lane feeding G-code tool number @p tool_number, as a slicer or
     *        a file names it. Where a backend's ToolState tools are heads (a
     *        tool changer), the number goes through the backend's own tool map
     *        (SlotInfo::mapped_tool), so an ASSIGN_TOOL remap or a gap in the
     *        numbers resolves the head that runs T<n>, not the n-th head.
     *        Elsewhere it is lane_feeding_tool(). Main thread.
     */
    [[nodiscard]] std::optional<ToolLane> lane_feeding_gcode_tool(int tool_number) const;

    /**
     * @brief Import HelixScreen 1.0's spool links, once, at connect.
     *
     * Reads the 1.0 per-tool links (Moonraker key helix-screen/
     * tool_spool_assignments, else tool_spools.json) and the bypass spool the
     * v34 config migration parked. Once the lanes are read, a tool changer
     * lane with no link takes its tool's spool through commit_slot_edit(), and
     * an empty bypass record takes the bypass spool; then the 1.0 copies are
     * deleted. Main thread.
     *
     * @param tool_spools_path The 1.0 file: tool_spools.json in the user
     *        config dir.
     */
    void start_legacy_spool_import(const std::string& tool_spools_path);

    /**
     * @brief Check if AMS is available
     * @return true if backend is set and AMS type is not NONE
     */
    [[nodiscard]] bool is_available() const;

    /**
     * @brief Whether the running backend has reported that no filament system
     *        stands behind its firmware object (AmsSystemInfo::external_spool_only).
     *
     * False while no backend runs or before it has reported, so a claim made at
     * discovery holds until the hardware has answered.
     */
    [[nodiscard]] bool filament_hardware_absent() const;

    /**
     * @brief Set Moonraker API for Spoolman integration
     *
     * When set, AmsState will automatically call set_active_spool() when
     * a slot with a Spoolman ID becomes loaded. Pass nullptr to disable.
     *
     * @param api IMoonrakerAPI instance (not owned)
     */
    void set_moonraker_api(IMoonrakerAPI* api);

    /**
     * @brief Set the store that remembers which spool a tag UID belongs to
     *
     * With one set, a tag a Lane Status Surface reader reports on a lane
     * (AmsBackend::lane_tag()) links the lane to its paired spool through the
     * same rules as a tag that names its spool, and a spool the user links
     * while the tag stays seated becomes that tag's pairing. nullptr turns both
     * off. set_moonraker_api() sets the app's store
     * (helix::ams::make_spool_tag_pairings()). Main thread only.
     */
    void set_spool_tag_pairings(std::shared_ptr<helix::ams::ISpoolTagPairings> pairings);

    /**
     * @brief The spool a lane's tag is paired with, when the user's pick of
     *        @p spool_id for the lane waits on their answer to move it
     *
     * Asked once per pick: nullopt after the question was put, and for a pick
     * that moves nothing. Main thread only.
     */
    [[nodiscard]] std::optional<int> tag_move_question(int slot_index, int spool_id);

    /**
     * @brief The user agreed to move the tag's pairing to the lane's spool
     *
     * Checks again that the tag, the lane's spool and the pairing are as asked
     * about. False when they are not, with nothing stored. Main thread only.
     */
    bool confirm_tag_move(int slot_index, int spool_id);

    /**
     * @brief Set callback for mock backend gcode response injection
     *
     * Stored and applied to any mock backends when they are added.
     * In production, real backends don't use this (gcode responses come
     * through the WebSocket). It lets mock backends simulate
     * action:prompt dialogs.
     *
     * @param callback Function that processes "// action:..." lines
     */
    void set_gcode_response_callback(std::function<void(const std::string&)> callback);

    // System-level Subject Accessors

    /**
     * @brief Get backend count subject
     * @return Subject holding the number of registered backends
     */
    lv_subject_t* get_backend_count_subject() {
        return &backend_count_;
    }

    /**
     * @brief Get the AMS data revision subject
     *
     * Ticks (monotonic int) every time a backend's state or slot data is synced
     * from a backend event. Deliberately a coarse "something changed, go look"
     * signal rather than a precise one: it fires for optimistic local writes as
     * well as firmware reports, so an observer must re-check the thing it
     * actually cares about rather than treating a tick as proof.
     *
     * Exists because AmsBackend::set_event_callback() is single-slot and
     * AmsState owns it (add_backend), so a second consumer cannot subscribe to
     * backend events directly. PrintStartController uses this to re-check
     * SlotRegistry::firmware_mapping_generation() while confirming a filament
     * remap restore (#1270).
     *
     * @return Subject holding a monotonically increasing revision counter
     */
    lv_subject_t* get_ams_data_revision_subject() {
        return &ams_data_revision_;
    }

    /// Ticks each time the backend reports an operation the firmware answered
    /// without starting (AmsBackend::kEventOperationIgnored), after the sync.
    lv_subject_t* get_ams_operation_ignored_subject() {
        return &ams_operation_ignored_;
    }

    /// Tick ams_data_revision. Main thread only; call it AFTER the sync it
    /// announces, so an observer that re-reads the backend sees synced values.
    void bump_data_revision() {
        lv_subject_set_int(&ams_data_revision_, lv_subject_get_int(&ams_data_revision_) + 1);
    }

    /**
     * @brief Get AMS type subject
     * @return Subject holding the AmsType enum (ams_type.h) as int
     */
    lv_subject_t* get_ams_type_subject() {
        return &ams_type_;
    }

    /**
     * @brief Get the "this AMS is a tool changer" subject
     * @return Subject holding 1 when is_tool_changer(type), else 0
     *
     * XML binds this instead of comparing ams_type to a literal. There are
     * three tool-changer AmsTypes and counting; a ref_value="4" binding sees
     * only one of them and shows filament controls on the rest.
     */
    lv_subject_t* get_is_tool_changer_subject() {
        return &ams_is_tool_changer_;
    }

    /**
     * @brief Get the "this AMS handles filament" subject
     * @return Subject holding 1 when is_filament_system(type), else 0
     *
     * NOT the negation of ams_is_tool_changer: a Snapmaker U1 is both. It swaps
     * toolheads AND runs a full load/unload state machine, so a control gated on
     * "is a tool changer" disappears on a machine that needs it.
     */
    lv_subject_t* get_is_filament_system_subject() {
        return &ams_is_filament_system_;
    }

    /**
     * @brief 1 while the backend refuses to let the nozzle be heated
     *
     * AmsBackend::nozzle_heat_blocked_reason(), as a subject the nozzle
     * temperature controls dim on. A tap still reaches TemperatureController,
     * which refuses with the reason.
     */
    lv_subject_t* get_nozzle_heat_blocked_subject() {
        return &ams_nozzle_heat_blocked_;
    }

    /// Why the primary backend refuses a nozzle target now, or empty. Main thread.
    [[nodiscard]] std::string nozzle_heat_blocked_reason() const;

    /// The primary backend's own line for a nozzle target
    /// (INozzleHeatCommand), or nullopt. Main thread.
    [[nodiscard]] std::optional<std::string> nozzle_target_gcode(const std::string& heater,
                                                                 double celsius) const;

    /**
     * @brief Get current action subject
     * @return Subject holding AmsAction enum as int
     */
    lv_subject_t* get_ams_action_subject() {
        return &ams_action_;
    }

    /**
     * @brief The primary backend's can_cancel_operation(), 0 or 1
     *
     * It can change with no action edge (a backend holding a Cancel keeps its
     * action), so a surface offering Cancel observes this too.
     */
    lv_subject_t* get_ams_can_cancel_subject() {
        return &ams_can_cancel_;
    }

    /**
     * @brief The primary backend's AmsSystemInfo::hidden_operation, 0 or 1
     *
     * Work cancel() acts on that the action subject does not show, so a
     * surface offering Abort observes this too.
     */
    lv_subject_t* get_ams_hidden_operation_subject() {
        return &ams_hidden_operation_;
    }

    /**
     * @brief 1 once every backend has read its lane records over the live
     *        connection, else 0 ("ams_lane_records_ready")
     *
     * Lane editing is disabled while it is 0: an edit made before the read
     * would overwrite records nobody has seen, and none is held to send later.
     */
    lv_subject_t* get_ams_lane_records_ready_subject() {
        return &ams_lane_records_ready_;
    }

    /**
     * @brief Get action detail string subject
     * @return Subject holding current operation description
     */
    lv_subject_t* get_ams_action_detail_subject() {
        return &ams_action_detail_;
    }

    /**
     * @brief Endless-spool status code, backend-neutral.
     *
     * Holds helix::printer::EndlessSpoolStatusKind as an int and is registered
     * for XML as `ams_endless_state`. 0 (Hidden) means the active backend has no
     * endless-spool mechanism, which is the one case where the status row has
     * nothing truthful to say - bind visibility to it with
     * `<bind_flag_if_eq subject="ams_endless_state" flag="hidden" ref_value="0"/>`.
     *
     * Every backend answers the same three-axis capability question, so a
     * per-firmware subject could only ever describe one printer's answer.
     */
    lv_subject_t* get_endless_state_subject() {
        return &ams_endless_state_;
    }

    /**
     * @brief Endless-spool status sentence, translated.
     *
     * Registered for XML as `ams_endless_text`. Computed by
     * helix::printer::endless_spool_status() from the active backend's
     * capabilities; may contain an embedded newline (the restriction reason on
     * its own line), so bind it to a `long_mode="wrap"` label.
     */
    lv_subject_t* get_endless_text_subject() {
        return &ams_endless_text_;
    }

    /**
     * @brief The AMS panel's Endless Spool chip (helix::printer::endless_spool_chip()):
     * `ams_endless_chip_shown` (1 shown), `ams_endless_chip_text` and
     * `ams_endless_chip_tone` (EndlessSpoolChipTone).
     */
    lv_subject_t* get_endless_chip_shown_subject() {
        return &ams_endless_chip_shown_;
    }
    lv_subject_t* get_endless_chip_text_subject() {
        return &ams_endless_chip_text_;
    }
    lv_subject_t* get_endless_chip_tone_subject() {
        return &ams_endless_chip_tone_;
    }

    /**
     * @brief 1 while the active backend lets the user switch Endless Spool on
     * and off (EndlessSpoolCapabilities::switchable), else 0.
     *
     * Registered for XML as `ams_endless_spool_switchable`; gates the one
     * Endless Spool switch in the device-operations overlay.
     */
    lv_subject_t* get_endless_spool_switchable_subject() {
        return &ams_endless_spool_switchable_;
    }

    /**
     * @brief 1 while Endless Spool is switched on (with or without a backup to
     * switch to), else 0. Registered for XML as `ams_endless_spool_on`.
     */
    lv_subject_t* get_endless_spool_on_subject() {
        return &ams_endless_spool_on_;
    }

    /**
     * @brief 1 while there is a filament system whose device operations can be
     * shown, else 0. Registered for XML as `ams_has_device_ops`.
     *
     * Every entry point to the device-operations overlay (the AMS sidebar's
     * Settings button, Settings > Printing) binds to this one subject, so they
     * appear and disappear together.
     */
    lv_subject_t* get_has_device_ops_subject() {
        return &ams_has_device_ops_;
    }

    /**
     * @brief Get the granular operation-phase subject.
     *
     * Holds the active load/unload sub-phase for backends that expose one
     * (currently Snapmaker U1): -1 = none/not-applicable, 0 = Home, 1 = Select,
     * 2 = Heat, 3 = Move (Retract on unload / Feed on load). Synced from
     * AmsSystemInfo::operation_phase in sync_from_backend(). Drives the sidebar
     * step bar's current step on the Snapmaker backend. Registered with
     * subjects_; observe with get_subjects_lifetime().
     *
     * @return Subject holding the operation phase index
     */
    lv_subject_t* get_ams_operation_phase_subject() {
        return &ams_operation_phase_;
    }

    /**
     * @brief Counter that moves when the backend's operation step list changes.
     *
     * Mirrors AmsSystemInfo::operation_steps_revision, set before the phase
     * so an observer rebuilds its bar against the new list and then receives
     * the index into it. Registered with subjects_; observe with
     * get_subjects_lifetime().
     */
    lv_subject_t* get_ams_operation_steps_revision_subject() {
        return &ams_operation_steps_revision_;
    }

    /**
     * @brief Get operation-indeterminate subject (0/1)
     *
     * 1 while an operation is active but its phase-progress feed has stalled past
     * the backend's threshold (~8s), so the live "Heat 225/230" number is frozen
     * and should be replaced by an indeterminate "Working…" busy state; 0
     * otherwise. Synced from AmsSystemInfo::operation_indeterminate in
     * sync_from_backend() (AD5X IFS drives it; other backends leave it 0).
     * Registered with subjects_; observe with get_subjects_lifetime().
     *
     * @return Subject holding the indeterminate busy flag (0/1)
     */
    lv_subject_t* get_ams_operation_indeterminate_subject() {
        return &ams_operation_indeterminate_;
    }

    /**
     * @brief Get system name subject
     * @return Subject holding AMS system display name (e.g., "Happy Hare", "AFC")
     */
    lv_subject_t* get_ams_system_name_subject() {
        return &ams_system_name_;
    }

    /**
     * @brief Get system logo path subject
     * @return Subject holding logo image path (e.g., "A:assets/images/ams/ercf_64.png")
     */
    lv_subject_t* get_ams_system_logo_subject() {
        return &ams_system_logo_;
    }

    /// 1 while the system has a logo for ams_system_logo; XML hides the image on 0.
    lv_subject_t* get_ams_system_has_logo_subject() {
        return &ams_system_has_logo_;
    }

    /// 1 when the system logo is full-color art (drawn untinted), 0 for a mono mark
    lv_subject_t* get_ams_system_logo_color_subject() {
        return &ams_system_logo_color_;
    }

    /**
     * @brief Get current slot subject
     * @return Subject holding current slot index (-1 if none)
     */
    lv_subject_t* get_current_slot_subject() {
        return &current_slot_;
    }

    /**
     * @brief Get pending target slot subject (for tool change animations)
     * @return Subject holding target slot index (-1 if no swap in progress)
     */
    lv_subject_t* get_pending_target_slot_subject() {
        return &pending_target_slot_;
    }

    /**
     * @brief Set pending target slot directly from UI (for early pulse during preheat)
     * @param slot Target slot index, or -1 to clear
     */
    void set_pending_target_slot(int slot);

    /**
     * @brief Get current tool subject
     * @return Subject holding current tool index (-1 if none)
     */
    lv_subject_t* get_current_tool_subject() {
        return &ams_current_tool_;
    }

    /**
     * @brief Get toolchange visibility subject (1=visible, 0=hidden)
     * Non-zero when the filament backend (AFC, Happy Hare) reports expected tool changes.
     */
    lv_subject_t* get_toolchange_visible_subject() {
        return &toolchange_visible_;
    }

    /**
     * @brief Get toolchange text subject ("2 / 5" formatted)
     * 1-based display: current_toolchange+1 of number_of_toolchanges, clamped to
     * the total. The +1 lives in the UI formatter, so every backend must have
     * already normalized its firmware counter to a 0-based index (-1 = none yet).
     * Empty string when not applicable.
     */
    lv_subject_t* get_next_load_text_subject() {
        return &ams_next_load_text_;
    }
    lv_subject_t* get_next_load_spool_subject() {
        return &ams_next_load_spool_;
    }

#if HELIX_HAS_AMS_DEVICE_EXTRAS
    /// The status line for a spool pending the next load: "Next load: #12 PLA",
    /// the material only when @p material names one, with the time left as m:ss
    /// when the assignment expires at @p expires_at (wall-clock seconds, 0 for
    /// never), read at @p now.
    [[nodiscard]] static std::string next_load_text(int spool_id, std::string_view material,
                                                    int64_t expires_at, int64_t now);
#endif

    lv_subject_t* get_toolchange_text_subject() {
        return &toolchange_text_;
    }
    /// The tool ("T3") a change under way is loading: the one the firmware names, else the
    /// target lane's mapped tool; "" when none.
    lv_subject_t* get_toolchange_next_text_subject() {
        return &toolchange_next_text_;
    }
    /// That lane's color (0xRRGGBB).
    lv_subject_t* get_toolchange_next_color_subject() {
        return &toolchange_next_color_;
    }
    /// 1 while the toolchange line has a tool to name.
    lv_subject_t* get_toolchange_next_shown_subject() {
        return &toolchange_next_shown_;
    }
    lv_subject_t* get_ams_current_toolchange_subject() {
        return &ams_current_toolchange_;
    }
    lv_subject_t* get_ams_number_of_toolchanges_subject() {
        return &ams_number_of_toolchanges_;
    }

    /**
     * @brief Get filament loaded subject
     * @return Subject holding 0 (not loaded) or 1 (loaded)
     */
    lv_subject_t* get_filament_loaded_subject() {
        return &filament_loaded_;
    }

    lv_subject_t* get_filament_runout_subject() {
        return &filament_runout_;
    }

    /**
     * @brief Get bypass active subject
     *
     * Bypass mode allows external spool to feed directly to toolhead,
     * bypassing the MMU/hub system.
     *
     * @return Subject holding 0 (bypass inactive) or 1 (bypass active)
     */
    lv_subject_t* get_bypass_active_subject() {
        return &bypass_active_;
    }

    /**
     * @brief Get external spool color subject
     * @return Subject holding 0xRRGGBB color or 0 if no external spool assigned
     */
    lv_subject_t* get_external_spool_color_subject() {
        return &external_spool_color_;
    }

    /**
     * @brief Get external spool material subject (string)
     * @return Subject holding the external spool's material name
     *         (e.g. "PLA"), "" if no external spool assigned. Pure reflector
     *         of get_external_spool_info() — updated at every site that
     *         updates external_spool_color_.
     */
    lv_subject_t* get_external_spool_material_subject() {
        return &external_spool_material_;
    }

    /**
     * @brief Get supports bypass subject
     * @return Subject holding 1 if backend supports bypass, 0 otherwise
     */
    lv_subject_t* get_supports_bypass_subject() {
        return &supports_bypass_;
    }

    /**
     * @brief Get feeder open subject
     * @return Subject holding 1 while the backend's frame-side feeder reports
     *         itself open (filament released), 0 when closed or absent
     */
    lv_subject_t* get_feeder_open_subject() {
        return &ams_feeder_open_;
    }

    /**
     * @brief The sensors on the filament path and what they say about the active lane
     *
     * Read from the backend's IPathSensors on every sync. `ams_path_sensor_count` is how many
     * there are (0 without the capability), `ams_path_sensor_conflict` is 1 while
     * path_truth() shows a conflict, and `ams_path_sensors_version` moves whenever either
     * list or verdict changes. Main thread. Without HELIX_HAS_PATH_SENSORS only the count and
     * conflict subjects exist, at 0, for the XML that binds them.
     */
    lv_subject_t* get_path_sensor_count_subject() {
        return &ams_path_sensor_count_;
    }
    lv_subject_t* get_path_sensor_conflict_subject() {
        return &ams_path_sensor_conflict_;
    }
#if HELIX_HAS_PATH_SENSORS
    [[nodiscard]] const std::vector<PathSensor>& path_sensors() const {
        return path_sensors_;
    }
    /// The active lane's verdict (classify_path_truth()); drawn is NONE with no active lane.
    [[nodiscard]] const PathTruth& path_truth() const {
        return path_truth_;
    }
    /// The active lane's route, in path order: what path_truth().conflict_sensor indexes.
    [[nodiscard]] const std::vector<PathSensor>& path_truth_route() const {
        return path_truth_route_;
    }
    /// The global slot path_truth() judged, -1 for none.
    [[nodiscard]] int path_truth_slot() const {
        return path_truth_slot_;
    }
    lv_subject_t* get_path_sensors_version_subject() {
        return &ams_path_sensors_version_;
    }
    /// Enable or disable one path sensor through the backend that publishes it.
    AmsError set_path_sensor_enabled(const std::string& id, bool enabled);
#endif // HELIX_HAS_PATH_SENSORS

    /**
     * @brief Get slot count subject
     * @return Subject holding total number of slots
     */
    lv_subject_t* get_slot_count_subject() {
        return &ams_slot_count_;
    }

    /**
     * @brief Get the "unit cards are width-starved" subject
     *
     * 1 when the overview's unit cards are too narrow to carry their full chrome,
     * so the cards drop decoration to protect their content. Written by
     * AmsOverviewPanel from the MEASURED card width (it depends on both the
     * breakpoint and the unit count, so no token or breakpoint alone can express
     * it); read declaratively by ams_unit_card.xml.
     */
    lv_subject_t* get_cards_compact_subject() {
        return &ams_cards_compact_;
    }

    /**
     * @brief The overview's unit cards carry their environment line
     *
     * 1 when every unit card with temperature or humidity has room for its
     * one-line readout under a full row of lane bars; 0 leaves the readout to
     * each unit's own page. Written by AmsOverviewPanel from measured widths;
     * read by ams_unit_card.xml.
     */
    lv_subject_t* get_cards_env_line_subject() {
        return &ams_cards_env_line_;
    }

    /**
     * @brief Get slots version subject
     *
     * Incremented whenever slot data changes. UI can observe this
     * to know when to refresh slot displays.
     *
     * @return Subject holding version counter
     */
    lv_subject_t* get_slots_version_subject() {
        return &slots_version_;
    }

    /**
     * @brief Get tool map version subject
     *
     * Incremented whenever tool_to_slot_map changes (e.g. user remaps
     * T0→T2). UI can observe this to refresh tool-color-dependent displays.
     *
     * @return Subject holding version counter
     */
    /**
     * @brief Death signal for the subjects this singleton owns.
     *
     * The per-slot accessors above hand out narrower tokens for subjects that
     * die on their own during rediscovery; this one covers the whole set, which
     * dies together in deinit_subjects(). Long-lived outside observers —
     * PrintStatusPanel watches get_current_color_subject() and
     * get_tool_map_version_subject() to recolor the gcode preview — must pass it
     * to observe_*(), or their guards dereference observer nodes that
     * deinit_subjects() freed.
     */
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    lv_subject_t* get_tool_map_version_subject() {
        return &tool_map_version_;
    }

    /**
     * @brief Get active-tool first-gate (port) filament-present subject (#991)
     *
     * 1 = filament present at the active tool's port/buffer sensor, 0 = absent.
     * The runout dialog observes this to gate Resume on auto-feed backends.
     * Registered with subjects_; observe with get_subjects_lifetime().
     *
     * @return Subject holding 1 (present) or 0 (absent)
     */
    lv_subject_t* get_active_tool_port_present_subject() {
        return &active_tool_port_present_;
    }

    /**
     * @brief Set the active-tool port-present flag (#991)
     *
     * Thread-safe: marshals the subject write to the main thread via
     * queue_update, so backends may call this from their WebSocket/background
     * status-update handler. Coalesces no-op writes.
     *
     * @param present true if filament is present at the active tool's port sensor
     */
    void set_active_tool_port_present(bool present);

    // Filament Path Visualization Subjects

    /**
     * @brief Get path topology subject
     * @return Subject holding PathTopology enum as int (0=linear, 1=hub)
     */
    lv_subject_t* get_path_topology_subject() {
        return &path_topology_;
    }

    /**
     * @brief Get path filament segment subject
     *
     * Indicates where the filament currently is along the path.
     *
     * @return Subject holding PathSegment enum as int
     */
    lv_subject_t* get_path_filament_segment_subject() {
        return &path_filament_segment_;
    }

    /**
     * @brief The lane a unit moves filament along on its own (SlotInfo::motion), and which way
     * @return Subject holding path_lane_motion_value(): -1 when no lane moves
     */
    lv_subject_t* get_path_lane_motion_subject() {
        return &path_lane_motion_;
    }

    /// The firmware's bowden progress (IGateSelector::get_bowden_progress()): 0-100 share of
    /// the bowden holding filament during a bowden move, -1 otherwise.
    lv_subject_t* get_path_bowden_progress_subject() {
        return &path_bowden_progress_;
    }

    /// The first lane of @p info that moves on its own, as `global_index * 3 + LaneMotion`; -1
    /// when none moves.
    static int path_lane_motion_value(const AmsSystemInfo& info);

    // Dryer Subject Accessors (for AMS systems with integrated drying)

    /**
     * @brief Get dryer supported subject
     * @return Subject holding 1 if dryer is available, 0 otherwise
     */
    lv_subject_t* get_dryer_supported_subject() {
        return &dryer_supported_;
    }

    /**
     * @brief Get dryer active subject
     * @return Subject holding 1 if currently drying, 0 otherwise
     */
    lv_subject_t* get_dryer_active_subject() {
        return &dryer_active_;
    }

    /**
     * @brief Get dryer current temperature subject
     * @return Subject holding current temp in degrees C (integer)
     */
    lv_subject_t* get_dryer_current_temp_subject() {
        return &dryer_current_temp_;
    }

    /**
     * @brief Get dryer target temperature subject
     * @return Subject holding target temp in degrees C (integer, 0 = off)
     */
    lv_subject_t* get_dryer_target_temp_subject() {
        return &dryer_target_temp_;
    }

    /**
     * @brief Get dryer remaining minutes subject
     * @return Subject holding minutes remaining
     */
    lv_subject_t* get_dryer_remaining_min_subject() {
        return &dryer_remaining_min_;
    }

    /**
     * @brief Get dryer progress percentage subject
     * @return Subject holding 0-100 progress, or -1 if not drying
     */
    lv_subject_t* get_dryer_progress_pct_subject() {
        return &dryer_progress_pct_;
    }

    /**
     * @brief Get dryer current temperature text subject
     * @return Subject holding formatted temp string (e.g., "45C")
     */
    lv_subject_t* get_dryer_current_temp_text_subject() {
        return &dryer_current_temp_text_;
    }

    /**
     * @brief Get dryer target temperature text subject
     * @return Subject holding formatted temp string (e.g., "55C" or "---")
     */
    lv_subject_t* get_dryer_target_temp_text_subject() {
        return &dryer_target_temp_text_;
    }

    /**
     * @brief Get dryer time remaining text subject
     * @return Subject holding formatted time string (e.g., "2:30 left" or "")
     */
    lv_subject_t* get_dryer_time_text_subject() {
        return &dryer_time_text_;
    }

    /// Select which AMS unit the scalar dryer subjects mirror (the opened unit).
    void set_dryer_mirror_unit(int unit);

    // Clog Detection Meter Subjects

    /**
     * @brief Get clog meter mode subject
     * @return Subject holding mode (0=none, 1=encoder, 2=flowguard, 3=buffer fault,
     *         4=motion sensor)
     */
    lv_subject_t* get_clog_meter_mode_subject() {
        return &clog_meter_mode_;
    }

    /**
     * @brief Get clog meter value subject
     * @return Subject holding 0-100 (encoder/afc) or -100..+100 (flowguard)
     */
    lv_subject_t* get_clog_meter_value_subject() {
        return &clog_meter_value_;
    }

    /**
     * @brief Get clog meter warning subject
     * @return Subject holding 0=ok, 1=warning
     */
    lv_subject_t* get_clog_meter_warning_subject() {
        return &clog_meter_warning_;
    }

    lv_subject_t* get_clog_meter_status_subject() {
        return &clog_meter_status_;
    }
    lv_subject_t* get_clog_meter_danger_pct_subject() {
        return &clog_meter_danger_pct_;
    }
    lv_subject_t* get_clog_meter_peak_pct_subject() {
        return &clog_meter_peak_pct_;
    }
    lv_subject_t* get_clog_meter_center_text_subject() {
        return &clog_meter_center_text_;
    }
    lv_subject_t* get_clog_meter_label_left_subject() {
        return &clog_meter_label_left_;
    }
    lv_subject_t* get_clog_meter_label_right_subject() {
        return &clog_meter_label_right_;
    }
    lv_subject_t* get_clog_meter_note_kind_subject() {
        return &clog_meter_note_kind_;
    }
    lv_subject_t* get_clog_meter_note_text_subject() {
        return &clog_meter_note_text_;
    }

    /**
     * @brief The last minute of one buffer reading, for the trace beside a slider
     * @param unit Unit position, or -1 for the system-level reading (buffer_reading(info, -1))
     *
     * A unit with no reading of its own still has a trace: a sensorless unit
     * mirrors the system reading, or records a gap (one invalid point) when
     * there is none. Main thread only.
     */
    [[nodiscard]] const BufferTrace& buffer_trace(int unit) const;

    /// The system-level buffer reading (buffer_reading(info, -1)), as the home
    /// widget and the loaded card bind it. Observe with get_subjects_lifetime().
    lv_subject_t* get_buffer_present_subject() {
        return &buffer_present_;
    }
    lv_subject_t* get_buffer_slider_subject() {
        return &buffer_slider_;
    }
    lv_subject_t* get_buffer_bias_pct_subject() {
        return &buffer_bias_pct_;
    }
    lv_subject_t* get_buffer_status_subject() {
        return &buffer_status_;
    }
    /// BufferGauge of the reading: 0 two-ended bias, 1 one-sided fill.
    lv_subject_t* get_buffer_gauge_subject() {
        return &buffer_gauge_;
    }
    /// Pressure 0..100 of a fill reading; 0 for a bias reading.
    lv_subject_t* get_buffer_value_pct_subject() {
        return &buffer_value_pct_;
    }
    /// Set point 0..100 of a fill reading; -1 without one or for a bias reading.
    lv_subject_t* get_buffer_target_pct_subject() {
        return &buffer_target_pct_;
    }
    lv_subject_t* get_buffer_label_subject() {
        return &buffer_label_;
    }
    lv_subject_t* get_buffer_value_text_subject() {
        return &buffer_value_text_;
    }
    lv_subject_t* get_buffer_short_text_subject() {
        return &buffer_short_text_;
    }
    lv_subject_t* get_buffer_lean_text_subject() {
        return &buffer_lean_text_;
    }
    lv_subject_t* get_buffer_target_text_subject() {
        return &buffer_target_text_;
    }
    lv_subject_t* get_clog_meter_mode_text_subject() {
        return &clog_meter_mode_text_;
    }

    /// One clog-meter sample's subjects, as ClogMeterModel reads them.
    struct ClogMeterSubjects {
        lv_subject_t* mode;
        lv_subject_t* value;
        lv_subject_t* warning;
        lv_subject_t* status;
        lv_subject_t* mode_text;
        lv_subject_t* danger_pct;
        lv_subject_t* peak_pct;
        lv_subject_t* peak_lo_pct;
        lv_subject_t* center_text;
        lv_subject_t* label_left;
        lv_subject_t* label_right;
        lv_subject_t* safe;
    };

    /**
     * @brief The subjects the clog meter is published on, as ClogMeterModel reads them
     *
     * Observe with get_subjects_lifetime().
     */
    [[nodiscard]] ClogMeterSubjects clog_meter_subjects();

    /// What the clog meter's reading is computed from, kept from the last sync
    /// so a configured meter can compute its own reading between syncs.
    struct ClogInputs {
        AmsSystemInfo::ClogSources sources;
        FlowguardInfo flowguard;
        EncoderClogInfo encoder;
        /// The first unit's buffer health whose fault detection is on.
        std::optional<BufferHealth> fault_buffer;
        AmsType type = AmsType::NONE;
        int clog_detection = 0;
        int encoder_flow_rate = -1;
        std::optional<ClogMotionSensor> motion;
        bool print_running = false;
        bool feeder_empty = false; ///< The active tool's feeder port sees no filament
    };
    /**
     * @brief Publish the reading a configured clog meter shows onto @p out
     *
     * The clog_meter_* subjects carry the unconfigured reading (automatic
     * source, the source's own danger threshold). A meter with its own config
     * publishes its reading onto its own subjects, from the inputs of the last
     * sync, whenever get_clog_meter_revision_subject() moves.
     *
     * @param source 0=auto (priority logic), 1=encoder, 2=flowguard, 3=buffer fault
     * @param danger_threshold 0=the source's own, 50-90=where the danger zone starts
     */
    void publish_clog_meter(const ClogMeterSubjects& out, int source, int danger_threshold);

    /// Moves on every clog meter sync; observe with get_subjects_lifetime().
    lv_subject_t* get_clog_meter_revision_subject() {
        return &clog_meter_revision_;
    }

    /**
     * @brief Re-sync the clog meter whenever a filament motion sensor changes
     *
     * A plain Klipper filament_motion_sensor is the clog meter's last-priority
     * source (#1823), and it changes without any AMS backend sync. Call after
     * FilamentSensorManager::init_subjects(); idempotent.
     */
    void install_motion_sensor_observer();

    /**
     * @brief Get current modal target temperature
     * @return Temperature in degrees C
     */
    [[nodiscard]] int get_modal_target_temp() const {
        return lv_subject_get_int(const_cast<lv_subject_t*>(&modal_target_temp_));
    }

    /**
     * @brief Get current modal duration
     * @return Duration in minutes
     */
    [[nodiscard]] int get_modal_duration_min() const {
        return lv_subject_get_int(const_cast<lv_subject_t*>(&modal_duration_min_));
    }

    lv_subject_t* get_modal_target_temp_subject() {
        return &modal_target_temp_;
    }
    lv_subject_t* get_modal_duration_subject() {
        return &modal_duration_min_;
    }

    /**
     * @brief Adjust modal target temperature
     * @param delta_c Change in degrees (+5 or -5)
     */
    void adjust_modal_temp(int delta_c);

    /**
     * @brief Adjust modal duration
     * @param delta_min Change in minutes (+30 or -30)
     */
    void adjust_modal_duration(int delta_min);

    /**
     * @brief Set modal values from a preset
     * @param temp_c Target temperature
     * @param duration_min Duration in minutes
     */
    void set_modal_preset(int temp_c, int duration_min);

    // Currently Loaded Display Subjects (for reactive "Currently Loaded" card)

    /**
     * @brief Get current material text subject
     * @return Subject holding material/color text (e.g., "Red PLA", "External", "---")
     */
    lv_subject_t* get_current_material_text_subject() {
        return &current_material_text_;
    }

    /**
     * @brief Get current slot text subject
     * @return Subject holding slot text (e.g., "Slot 1", "Bypass", "None")
     */
    lv_subject_t* get_current_slot_text_subject() {
        return &current_slot_text_;
    }

    /**
     * @brief Get current weight text subject
     * @return Subject holding weight text (e.g., "450g", "")
     */
    lv_subject_t* get_current_weight_text_subject() {
        return &current_weight_text_;
    }

    /**
     * @brief Get current has weight subject
     * @return Subject holding 1 if weight data available, 0 otherwise (for visibility binding)
     */
    lv_subject_t* get_current_has_weight_subject() {
        return &current_has_weight_;
    }

    /// 1 while ams_current_material_text names a filament, 0 while it is
    /// empty or the unloaded placeholder.
    lv_subject_t* get_current_has_material_subject() {
        return &current_has_material_;
    }

    /**
     * @brief Get current color subject
     * @return Subject holding 0xRRGGBB color value for the swatch
     */
    lv_subject_t* get_current_color_subject() {
        return &current_color_;
    }

    /**
     * @brief The loaded filament's multi-colour list (CSV, SlotInfo::multi_color_hexes)
     *
     * Written before current_color, so a current_color observer reads the matching list.
     */
    lv_subject_t* get_current_colors_subject() {
        return &current_colors_;
    }

    /**
     * @brief The loaded filament's finish, by name (filament_finish_name(SlotInfo::finish()))
     *
     * Written before current_color, so a current_color observer reads the matching finish.
     */
    lv_subject_t* get_current_finish_subject() {
        return &current_finish_;
    }

    /**
     * @brief Whether the loaded filament is translucent (SlotInfo::translucent), 0 or 1
     *
     * Written before current_color, so a current_color observer reads the matching flag.
     */
    lv_subject_t* get_current_translucent_subject() {
        return &current_translucent_;
    }

    /// The loaded filament as a swatch paints it, read from the subjects
    /// above. Main thread only.
    struct LoadedPaint {
        uint32_t rgb = 0;
        std::string multi_color_hexes;
        FilamentFinish finish = FilamentFinish::None;
        bool translucent = false;
    };
    [[nodiscard]] LoadedPaint current_paint() {
        const char* colors = lv_subject_get_string(&current_colors_);
        const char* finish = lv_subject_get_string(&current_finish_);
        return {static_cast<uint32_t>(lv_subject_get_int(&current_color_)) & 0xFFFFFF,
                colors ? colors : "", filament_finish_of(finish ? finish : ""),
                lv_subject_get_int(&current_translucent_) != 0};
    }

    /**
     * @brief Get current fill percent subject
     * @return Subject holding the loaded spool's fill in the
     *         SlotInfo::display_fill_pct() encoding (0-100, -1 = no data)
     */
    lv_subject_t* get_current_fill_pct_subject() {
        return &current_fill_pct_;
    }

    // Per-Slot Subject Accessors

    /**
     * @brief Get slot color subject for a specific slot
     *
     * Holds 0xRRGGBB color value for UI display.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_color_subject(int slot_index);

    /**
     * @brief Get slot status subject for a specific slot
     *
     * Holds SlotStatus enum as int.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_status_subject(int slot_index);

    /**
     * @brief Get per-lane LaneState subject for a specific slot
     *
     * Holds helix::ui::LaneState (classify_lane) as int. THE presentation
     * input for every surface that draws a lane. XML name:
     * ams_slot_<n>_lane_state.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_lane_state_subject(int slot_index);

    /**
     * @brief Get per-slot error-flag subject
     *
     * 1 when the slot is BLOCKED or carries a SlotError, else 0 - the same
     * derivation the lane-bar consumers compute from SlotInfo. XML name:
     * ams_slot_<n>_has_error.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_has_error_subject(int slot_index);

    /**
     * @brief Get per-slot error-severity subject
     *
     * Holds SlotError::Severity as int; INFO when the slot carries no error.
     * XML name: ams_slot_<n>_error_severity.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_error_severity_subject(int slot_index);

    /**
     * @brief Token'd slot subject accessors for observers.
     *
     * Each sets @p lifetime to get_subjects_lifetime(), which dies in
     * deinit_subjects(), and observers MUST hold it. An out-of-range slot
     * returns nullptr with an empty token.
     */
    [[nodiscard]] lv_subject_t* get_slot_lane_state_subject(int slot_index,
                                                            SubjectLifetime& lifetime);
    [[nodiscard]] lv_subject_t* get_slot_has_error_subject(int slot_index,
                                                           SubjectLifetime& lifetime);
    [[nodiscard]] lv_subject_t* get_slot_error_severity_subject(int slot_index,
                                                                SubjectLifetime& lifetime);
    [[nodiscard]] lv_subject_t* get_slot_color_subject(int slot_index, SubjectLifetime& lifetime);
    [[nodiscard]] lv_subject_t* get_slot_status_subject(int slot_index, SubjectLifetime& lifetime);

    /**
     * @brief Get remaining filament subject for a specific slot
     *
     * Holds formatted remaining amount string ("52m", "432g", or "").
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_remaining_subject(int slot_index);

    /**
     * @brief Get the drying-state subject for a specific slot (primary backend)
     *
     * Holds a helix::printer::ZoneDryingState as int: Idle everywhere except a dryer
     * that drives its gates one by one.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_drying_subject(int slot_index);

    /**
     * @brief Get per-slot material-type subject (primary backend's flat array).
     *
     * Holds the last-synced material string ("PLA", "PETG", …, or "" when the
     * lane has no material). Written by the status-sync path; a delta bumps
     * slots_version so the panel's refresh_slots() re-reads the material label
     * even when the color/status did not change (#1065: on native ZMOD AD5X a
     * type change keeps the same color, which alone would leave the label stale).
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_material_subject(int slot_index);

    /// Token'd overload; @see get_slot_color_subject(int, SubjectLifetime&)
    [[nodiscard]] lv_subject_t* get_slot_material_subject(int slot_index,
                                                          SubjectLifetime& lifetime);

    /**
     * @brief Get per-slot spool-name subject (primary backend's flat array).
     *
     * Holds the name the slot card shows above its material
     * (helix::slot_card_name(): the brand, then the cached Spoolman vendor),
     * or "" when there is none or it is "Generic". Written
     * wherever the material subject is, and re-derived by refresh_slot_names()
     * when a Spoolman identity arrives.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_name_subject(int slot_index);

    /// Token'd overload; @see get_slot_color_subject(int, SubjectLifetime&)
    [[nodiscard]] lv_subject_t* get_slot_name_subject(int slot_index, SubjectLifetime& lifetime);

    /**
     * @brief Re-derive the backend's per-slot name subjects
     *
     * A Spoolman identity changes what a slot is called without changing the
     * slot, so no backend event carries it. SpoolmanManager calls this when it
     * caches a new identity. Main thread only.
     */
    void refresh_slot_names();

    /**
     * @brief Get per-slot fill-level subject (primary backend).
     *
     * Holds the fill percent as an int using the SlotInfo::display_fill_pct
     * encoding: 0-100 real fill, or -1 when there is no data (observer should
     * leave the render untouched). Written by the sync loop, observed inside the
     * ams_slot widget so the spool fill renders from state on EVERY panel — no
     * panel has to push fill imperatively.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_fill_subject(int slot_index);

    /// Token'd overload; @see get_slot_color_subject(int, SubjectLifetime&)
    [[nodiscard]] lv_subject_t* get_slot_fill_subject(int slot_index, SubjectLifetime& lifetime);

    /**
     * @brief Per-slot paint key: changes whenever the slot's multi-colour list
     *        or finish does, so a swatch observing it beside the colour subject
     *        repaints when only those change (SlotInfo::paint_key()).
     *
     * Same token rule as get_slot_color_subject(int, SubjectLifetime&).
     */
    [[nodiscard]] lv_subject_t* get_slot_paint_subject(int slot_index, SubjectLifetime& lifetime);

    // Per-Slot LIVE State Subject Accessors
    //
    // These reflect real-time, Moonraker-fed per-slot state the panel observes
    // to redraw the filament path and active-lane highlight as sensors change.
    // The arrays live in the singleton but are registered with subjects_, so
    // deinit_subjects() frees their observers like the color / status /
    // remaining subjects above. Observe through the (slot, SubjectLifetime&)
    // overload, which hands out get_subjects_lifetime().

    /**
     * @brief Get per-slot filament path-segment subject.
     *
     * Holds the PathSegment enum value (as int) from
     * AmsBackend::get_slot_filament_segment(slot). Drives the per-slot path
     * canvas redraw.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_segment_subject(int slot_index);
    [[nodiscard]] lv_subject_t* get_slot_segment_subject(int slot_index, SubjectLifetime& lifetime);

    /**
     * @brief Get per-slot toolhead-present subject.
     *
     * Holds 0/1 from AmsBackend::slot_has_filament_at_toolhead(slot) — the live
     * per-slot toolhead/motion sensor. 0 when the backend has no such sensor.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_toolhead_present_subject(int slot_index);
    [[nodiscard]] lv_subject_t* get_slot_toolhead_present_subject(int slot_index,
                                                                  SubjectLifetime& lifetime);

    /**
     * @brief Get per-slot active-loaded subject.
     *
     * Holds 0/1 from AmsBackend::slot_is_actively_loaded(slot) — the single
     * source of truth for the active-lane highlight.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_slot_active_loaded_subject(int slot_index);
    [[nodiscard]] lv_subject_t* get_slot_active_loaded_subject(int slot_index,
                                                               SubjectLifetime& lifetime);

    // Per-Unit Subject Accessors (CFS environment sensors)

    /**
     * @brief Get temperature subject for a unit (tenths of degrees C)
     *
     * Value is in tenths of degrees C (e.g., 270 = 27.0C). 0 = no data.
     *
     * @param unit_index Unit index (0 to kMaxUnits-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_unit_temp_subject(int unit_index);

    /**
     * @brief Get humidity subject for a unit (percentage)
     *
     * Value is integer percentage (0-100). 0 = no data.
     *
     * @param unit_index Unit index (0 to kMaxUnits-1)
     * @return Subject pointer or nullptr if out of range
     */
    [[nodiscard]] lv_subject_t* get_unit_humidity_subject(int unit_index);

    // Per-Unit Environment Indicator Display Subjects

    /// Formatted temperature text for indicator (e.g., "24°C")
    [[nodiscard]] lv_subject_t* get_env_ind_temp_text_subject(int unit_index);

    /// Formatted humidity text for indicator (e.g., "46%")
    [[nodiscard]] lv_subject_t* get_env_ind_humidity_text_subject(int unit_index);

    /// Visibility flag for indicator (1=show, 0=hide)
    [[nodiscard]] lv_subject_t* get_env_ind_visible_subject(int unit_index);

    /// Drying active flag (1=drying, 0=passive)
    [[nodiscard]] lv_subject_t* get_env_ind_drying_active_subject(int unit_index);

    /// Humidity for the indicator's drop, in tenths of %RH; -1 with no reading
    [[nodiscard]] lv_subject_t* get_env_ind_humidity_subject(int unit_index);

    /// Humidity status for indicator (0=ok/green, 1=warn/yellow, 2=danger/red)
    [[nodiscard]] lv_subject_t* get_env_ind_humidity_status_subject(int unit_index);

    /// Humidity visibility flag (1=show, 0=hide - based on backend capability)
    [[nodiscard]] lv_subject_t* get_env_ind_humidity_visible_subject(int unit_index);

    /// Formatted drying text (e.g., "47°C -> 55°C  2:30 left")
    [[nodiscard]] lv_subject_t* get_env_ind_drying_text_subject(int unit_index);

    /// Select which AMS unit the detail-view env indicator mirrors.
    void set_detail_env_unit(int unit);
    [[nodiscard]] lv_subject_t* get_env_ind_detail_drying_active_subject() {
        return &env_ind_detail_drying_active_;
    }
    [[nodiscard]] lv_subject_t* get_env_ind_detail_temp_text_subject() {
        return &env_ind_detail_temp_text_;
    }
    [[nodiscard]] lv_subject_t* get_env_ind_detail_humidity_text_subject() {
        return &env_ind_detail_humidity_text_;
    }

    /// Bumps whenever the set of units with a running dryer changes. The unit view's
    /// off-page stubs read it: a unit on another page has no subject of its own to watch.
    [[nodiscard]] lv_subject_t* get_units_dryer_version_subject() {
        return &ams_units_dryer_version_;
    }

    // Direct State Update (called by backend event handler)

    /**
     * @brief Update state from backend system info
     *
     * Called internally when backend emits STATE_CHANGED event.
     * Updates all subjects from the current backend state.
     */
    void sync_from_backend();

    /**
     * @brief Update a single slot's subjects
     *
     * Called when backend emits SLOT_CHANGED event.
     *
     * @param slot_index Slot that changed
     */
    void update_slot(int slot_index);

    /**
     * @brief Update dryer subjects from backend dryer info
     *
     * Called when backend reports dryer state changes.
     * Updates all dryer-related subjects for UI binding.
     */
    void sync_dryer_from_backend();

    /**
     * @brief Update "Currently Loaded" display subjects from backend
     *
     * Called when current slot changes to update the reactive UI.
     * Updates material text, slot text, weight info, and color subjects.
     */
    void sync_current_loaded_from_backend();

    /**
     * @brief Update "Currently Loaded" display subjects using pre-fetched system info
     *
     * Avoids redundant get_system_info() call when the caller already has the info
     * (e.g., from sync_from_backend()). The provided info is used for the primary
     * backend (index 0); secondary backends are queried as needed.
     *
     * @param primary_info Pre-fetched system info from the primary backend
     */
    void sync_current_loaded_from_backend(const AmsSystemInfo& primary_info);

    /// Writes the loaded card's position header ("Gate 1") for @p slot_index on
    /// @p backend, prefixed with the unit name on multi-unit systems. @p info is @p backend's
    /// system info.
    void set_current_slot_header(AmsBackend& backend, const AmsSystemInfo& info, int slot_index);

    /**
     * @brief Set action detail text directly (for UI-managed states)
     *
     * Used when UI is managing a process (like preheat) that the backend
     * doesn't know about. Updates the ams_action_detail_ subject.
     *
     * @param detail The status text to display (e.g., "Heating to 230°C...")
     */
    void set_action_detail(const std::string& detail);

    /**
     * @brief Get external spool info, resolved through the bypass lane
     *
     * The bypass spool is a lane record (lane_name "bypass") in Moonraker's
     * database: among the primary backend's lane records when it holds them
     * (AmsBackend::holds_bypass_record()), otherwise in lane_data, read by
     * AmsState itself. The record is the binding; what the sources say about
     * the bound spool (the Spoolman poll's record, the consumption meter, an
     * edit in flight) is layered on via resolve(kBypassLaneId).
     * @return SlotInfo or nullopt if no spool is recorded
     */
    std::optional<SlotInfo> get_external_spool_info() const;

    /// The bypass record as last read, with an edit still in flight laid over
    /// it; no Spoolman details and no meter. The poll's stale guard, the edit
    /// diff and the consumption meter's baseline compare against this.
    std::optional<SlotInfo> raw_external_spool_info() const;

    /**
     * @brief Write @p info as the bypass spool's record
     *
     * The bypass lane shows it as Pending until the read that follows the
     * write echoes it; a failed write withdraws it.
     */
    void set_external_spool_info(const SlotInfo& info);

    /// The prompt about filament at the toolhead that no lane claims closed,
    /// by either action or a dismissal. Main thread.
    void unclaimed_toolhead_prompt_closed();
    /// Whether filament sits at the toolhead unclaimed right now, the backend
    /// idle and no print running: what the prompt's actions re-check at tap
    /// time. Main thread.
    [[nodiscard]] bool unclaimed_toolhead_now();

    /**
     * @brief Delete the bypass spool's record
     *
     * The spool is gone from the screen at once. A deletion that fails puts it back.
     *
     * @param done Hears how the deletion ended, on the main thread
     */
    void clear_external_spool_info(helix::ams::PendingSettled done = {});

    /// A person's Clear of the external spool: clear_external_spool_info(), and the server's
    /// active spool with it where this is the one that feeds.
    void clear_external_spool(helix::ams::PendingSettled done);

    /// Re-read the external spool and notify its subjects' observers, for a
    /// source filed on the bypass lane outside an edit (the meter, a load
    /// cell, a Spoolman answer).
    void refresh_external_spool();

    /// Amend the bypass record with what the bypass lane's Spoolman record
    /// states for the spool it links, and write it when that moved a field:
    /// persist_external_identity() for the bypass lane.
    void persist_external_spool_identity();

    /// Read the bypass record now, where AmsState keeps it (no backend holds
    /// it). The read runs at connect, after each write and on the poll.
    void refresh_bypass_record();

    /**
     * @brief Commit a backend-slot spool edit through every backing store.
     *
     * Single authority for spool assignment changes on backend slots. Order:
     * 1. S1: Spoolman server active spool — set when linking (id > 0), clear
     *    (post 0) when unlinking a previously-linked slot. Ungated on
     *    manages_active_spool() by design; whether the SET arm should be
     *    gated is an open question.
     * 2. S6: invalidate the old spool's identity cache when the link changed.
     * 3. S3: backend->commit_user_edit() (firmware SET_SPOOL_ID gcode rides inside
     *    its apply_user_edit()).
     * 4. S4+S7: sync_from_backend().
     *
     * The backend files the edit as the lane's Pending value and starts its
     * writes; the lane shows the edit until the write echoes, fails or times
     * out (helix::ams::await_pending() tells a caller which).
     *
     * Refused while the connection is lost or the lane records are unread.
     *
     * @param slot_index a global slot index on the primary backend.
     * @param origin SlotEditOrigin::User for an edit the user made in
     *        HelixScreen: a spool it links then becomes the pairing of a tag
     *        seated on the lane (set_spool_tag_pairings()).
     *
     * @return the AmsError from apply_user_edit. An error the backend marks
     *         AmsError::partially_applied still files what it applied. The
     *         result is also kept for take_slot_edit_result().
     */
    AmsError commit_slot_edit(int slot_index, const SlotInfo& original, const SlotInfo& info,
                              SlotEditOrigin origin = SlotEditOrigin::Automatic);

    /// Drop HelixScreen's record of @p slot_index and nothing else: what the
    /// firmware holds for the lane stays and shows. The spool the record linked
    /// stops being the active one, as on an unlink. For a record the firmware
    /// has contradicted. Main thread.
    AmsError drop_slot_record(int slot_index);

    /**
     * @brief Take back a user edit (the Undo of a spool-assigned toast)
     *
     * The lane keeps the tool it serves now, which is not the edit's to put back. Otherwise
     * commit_slot_edit(@p slot_index, @p after, @p before, User), which also puts the lane's
     * tag back to the pairing it had before that edit, without asking: only while the tag, and
     * the pairing the edit made, are still as that edit left them.
     */
    AmsError undo_slot_edit(int slot_index, const SlotInfo& after, const SlotInfo& before);

    /// Runs after a lane (kBypassSlotIndex: the external spool) took an edit, or lost its
    /// spool with no edit, with what it held before and what it was given. One listener:
    /// the link between lanes and the printer's spool registry. Main thread.
    using LaneEditListener = std::function<void(int slot_index, const SlotInfo& before,
                                                const SlotInfo& after, SlotEditOrigin origin)>;
    void set_lane_edit_listener(LaneEditListener listener);

    /// Runs when the pairing store's answer turns a user's earlier pick into a tag move, which
    /// waits for the user's yes (confirm_tag_move()). One listener: the question on screen.
    /// Without one the tag keeps its pairing. Main thread.
    using TagMoveListener = std::function<void(int slot_index, const SlotInfo& lane)>;
    void set_tag_move_listener(TagMoveListener listener);

    /// The result of the last commit_slot_edit() on @p slot_index, taken (a
    /// second call answers nullopt). Lets the spool editor, which hands its
    /// edit to a caller's completion, learn whether the commit was refused.
    /// Main thread.
    [[nodiscard]] std::optional<AmsError> take_slot_edit_result(int slot_index);

    /**
     * @brief Link a backend slot to a Spoolman spool, the way a person's pick does.
     *
     * The slot as the backend shows it now, with @p spool's identity laid over
     * it (apply_spool_to_slot()), committed through commit_slot_edit(). The one
     * path for every surface that links a whole spool: the QR scan, and a tag
     * that names a spool.
     *
     * @return the commit's error, and the slot before and after the link so a
     *         caller can offer the edit's follow-up
     */
    struct SpoolLink {
        AmsError error;
        SlotInfo original;
        SlotInfo linked;
    };
    SpoolLink link_spool_to_slot(int slot_index, const SpoolInfo& spool,
                                 SlotEditOrigin origin = SlotEditOrigin::Automatic);

    /**
     * @brief Commit an external-spool assignment through every backing store.
     *
     * Non-empty (spoolman_id > 0 OR material set) → S5 persist via
     * set_external_spool_info; empty → S5 erase via clear_external_spool_info
     * (an empty assigned=true record is never persisted).
     * S1: set/clear the Spoolman server active spool to match.
     * S6: invalidate the replaced link's identity cache entry on a link change
     * (mirrors commit_slot_edit).
     */
    void commit_external_spool_edit(const SlotInfo& info,
                                    SlotEditOrigin origin = SlotEditOrigin::Automatic);

    /**
     * @brief Server-first variant for callers that must gate the local store
     * write on the server round-trip (SpoolmanPanel::set_active_spool).
     *
     * S6 runs up front. When info links a spool (spoolman_id > 0), S1's
     * set_active_spool() is issued with the caller's completion: on server
     * success the S5+S7 store subset runs and on_committed fires (both on the
     * main thread); on server failure on_error fires (main thread) and no
     * store is written. Manual entries and clears have no server identity to
     * gate on — the clear arm fires fire-and-forget exactly like the sync
     * commit, the store subset runs at once, and on_committed fires
     * immediately.
     */
    void commit_external_spool_edit(const SlotInfo& info, std::function<void()> on_committed,
                                    std::function<void(const MoonrakerError& err)> on_error);

    /**
     * @brief Set the current AMS action state directly
     *
     * Used by UI to indicate operation in progress (e.g., during UI-managed preheat
     * before backend starts). Triggers XML binding updates for action-dependent UI.
     *
     * @param action The action state to set
     */
    void set_action(AmsAction action);

    /**
     * @brief Keep the current action through backend silence for up to @p budget
     *
     * For a UI-started operation on a backend that publishes nothing until its
     * firmware starts: while held, a sync that finds the backend IDLE leaves the
     * current action alone. The first busy action the backend reports takes over
     * and ends the hold, so its own IDLE at the end then resolves the operation.
     * Calling again restarts the budget. Main thread only.
     */
    void hold_optimistic_action(std::chrono::milliseconds budget);

    /// @brief End a hold_optimistic_action() early; the next sync copies the backend.
    void release_optimistic_action();

    /// @brief Whether a hold_optimistic_action() is in force. Main thread only.
    [[nodiscard]] bool optimistic_action_held() const;

    /// @brief Subject holding the current toolchange narration phase index (-1 = none).
    lv_subject_t* get_toolchange_step_subject() {
        return &toolchange_step_;
    }

    /// @brief Active toolchange operation (used by the narration router to resolve phases).
    StepOperationType get_active_step_operation() const {
        return active_step_operation_.load(std::memory_order_relaxed);
    }

    /// @brief Set the active toolchange operation kind.
    ///
    /// Out-of-line because a change of operation also has to drop the narration
    /// high-water mark: phase indices are template-relative, and each
    /// StepOperationType has its own template. The last narrated phase id is
    /// re-resolved against the new template; an index with no id to re-resolve
    /// is dropped.
    void set_active_step_operation(StepOperationType op);

    /// Publish the narration phase @p id names in the active operation's
    /// template (MAIN THREAD ONLY). An id the template does not contain is held
    /// and resolved again when the operation changes, so a phase narrated
    /// before the step bar knows its operation still reaches it.
    ///
    /// AmsBackend::kHeatPhaseId with @p heat_target_deci (the temperature the
    /// narration named) is a heat WAIT: the bar stays on it until the active
    /// extruder reaches that temperature or another phase is narrated, then
    /// returns to the phase the wait interrupted, if any. Without a temperature
    /// it is published like any other phase.
    void apply_narration_phase_id(const std::string& id,
                                  std::optional<int> heat_target_deci = std::nullopt);

    /// Set the current toolchange narration phase index (MAIN THREAD ONLY).
    /// Also mirrors the human label into ams_action_detail for the status line.
    /// index = -1 clears.
    ///
    /// The published index is LATCHED so it can only move forwards within one
    /// operation — see the implementation for why a firmware may legitimately
    /// re-narrate an earlier phase. index = 0 (the template's first phase) and
    /// index = -1 both reset the latch.
    void set_narration_phase(int index, const std::string& label);

    /**
     * @brief Check if a filament operation (load/unload) is currently active
     *
     * Used by FilamentSensorManager to suppress spurious sensor toasts while
     * filament is being intentionally moved through sensors.
     *
     * @return true if AMS is actively loading, unloading, or performing related ops
     */
    /**
     * @brief Take the one-shot "an unload just finished" runout grace.
     *
     * True at most once per unload. The companion to
     * is_filament_operation_active(): that answers "is filament moving right
     * now", this answers "did the removal we are about to react to come from an
     * unload the user just asked for". Retired if filament returns first.
     */
    [[nodiscard]] bool consume_post_unload_runout_grace();

    /**
     * @brief Is the post-unload grace armed, without spending it?
     *
     * The idle runout modal is the grace's CONSUMER; surfaces that merely want
     * to stay quiet during the same window (the "Filament removed" toast) must
     * not race it for the single shot, or whichever sees the sensor edge first
     * silently disarms the other. Same expiry as consume_post_unload_runout_grace().
     */
    [[nodiscard]] bool post_unload_runout_grace_armed();

    bool is_filament_operation_active();

    /**
     * @brief Record that a lane just completed an unload
     *
     * Called by the Snapmaker U1 backend when channel_state reaches
     * "unload_finish" for a slot. The user is then expected to pull the
     * filament out of that lane, which fires the per-lane runout sensor a few
     * seconds later. FilamentSensorManager queries was_slot_recently_unloaded()
     * to suppress the runout-guidance modal during the grace window.
     *
     * Thread-safe; may be called from the WebSocket background thread.
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     */
    void mark_slot_unloaded(int slot_index);

    /**
     * @brief Check whether a lane completed an unload within the grace window
     *
     * @param slot_index Slot index (0 to kMaxSlots-1)
     * @return true if mark_slot_unloaded(slot_index) was called within the last
     *         RunoutGrace::WINDOW
     */
    bool was_slot_recently_unloaded(int slot_index) const;

    /**
     * @brief Bump the slots version counter to trigger UI refresh
     *
     * Call after modifying slot data (weights, endless spool config, etc.)
     * to notify observers and redraw the AMS panel. Drops every system_info()
     * reading, so the observers it wakes see the modified data.
     */
    void bump_slots_version();

  private:
    friend class AmsStateTestAccess;

    /// The primary backend's first lane whose mapped_tool is @p tool.
    [[nodiscard]] std::optional<ToolLane> lane_mapped_to_tool(int tool) const;

    /// The backend's system_info() reading and the generation it was read at.
    struct SystemInfoSnapshot {
        std::shared_ptr<const AmsSystemInfo> info;
        uint64_t generation = 0;
    };

    /// Read the backend's system info and keep it as the system_info() reading.
    /// nullptr when no backend is registered.
    std::shared_ptr<const AmsSystemInfo> read_system_info() const;

    /// Drop every system_info() reading. Safe from any thread.
    void invalidate_system_info() {
        system_info_generation_.fetch_add(1, std::memory_order_acq_rel);
    }

    /// bump_slots_version() without dropping the readings, for the sync paths
    /// whose bump announces the reading they just took.
    void bump_slots_version_from_sync();

    /// Current while its generation matches.
    mutable SystemInfoSnapshot system_info_snapshot_;
    /// Advanced by every invalidation, including backend events on their own thread.
    std::atomic<uint64_t> system_info_generation_{1};

    /** @brief Fire external_spool_color_ subject to notify observers of spool changes */
    void notify_external_spool_changed(const SlotInfo& info);

    /// set_external_spool_info() without the notify, for a caller that still
    /// has lane sources to file before observers may re-read the record.
    void store_external_spool_info(const SlotInfo& info);

    /// The backend holding the bypass record (the primary, when it answers
    /// holds_bypass_record()), or nullptr when AmsState keeps it.
    [[nodiscard]] AmsBackend* bypass_record_holder() const;
    /// The bypass record as its holder's last read found it.
    [[nodiscard]] std::optional<helix::ams::FilamentSlotOverride> bypass_record() const;
    /// Write @p record as the bypass record, or delete it (null).
    void write_bypass_record(const helix::ams::FilamentSlotOverride* record);
    /// A read of AmsState's bypass store landed. Main thread.
    void adopt_bypass_records(const std::unordered_map<int, helix::ams::LaneDataRecord>& records);
    /// Start or stop AmsState's bypass reads to follow api_. Main thread.
    void restart_bypass_reads();
    /// Whether the bypass record's holder has read it, so its absence is
    /// Moonraker's answer. Main thread.
    [[nodiscard]] bool bypass_record_known() const;
    /// A filament system that keeps its lane records outside lane_data now
    /// holds the bypass record: once it has read its lane records and holds
    /// none, give it the record AmsState last read from its own store, and
    /// delete AmsState's copy once the holder's read shows it. Runs after every
    /// sync. Main thread.
    void hand_bypass_record_to_holder();
    /// Discovery found no filament system: when AmsState's own store holds no
    /// bypass record, take the one a departed system left in its private
    /// namespace. Once per printer connection. Main thread.
    void reclaim_orphaned_bypass_record();
    /// Delete the bypass record from AmsState's own store, if a fresh read
    /// still finds it there. Main thread.
    void delete_own_bypass_copy();
    /// A private namespace @p ns answered reclaim_orphaned_bypass_record()
    /// with @p doc, read on connection @p connection: copy its bypass record
    /// into AmsState's own store. Main thread.
    void take_orphaned_bypass_record(uint64_t connection, const std::string& ns,
                                     const nlohmann::json& doc);
    /// Ask about filament at the toolhead that no lane claims, once per
    /// occurrence (ams::UnclaimedToolheadPromptGate). Main thread.
    void sync_unclaimed_toolhead(AmsBackend* backend, const AmsSystemInfo& info);
    /// What the prompt rule reads of @p backend now.
    [[nodiscard]] helix::ams::UnclaimedToolheadReading
    read_unclaimed_toolhead(AmsBackend* backend, const AmsSystemInfo& info);
    /// A new primary backend: no prompt until its startup grace is over.
    void restart_unclaimed_toolhead_grace();
    /// Write what start_legacy_spool_import() read, each half once its lanes
    /// are read. Runs after every sync and bypass read. Main thread.
    void run_legacy_spool_import();
    /// One tool's import write ended (@p written: Moonraker echoed it) in the
    /// import @p generation started. Main thread.
    void legacy_tool_settled(uint64_t generation, int tool, bool written);
    /// Every tool's import write has ended: take the imported links out of
    /// the 1.0 copies, keeping the owed ones for the next connect. Main thread.
    void finish_legacy_tool_import();
    /// The bypass import write ended in the import @p generation started; a
    /// written one (or nothing to write) lets the parked block go. Main thread.
    void legacy_bypass_settled(uint64_t generation, bool written);

    /// Writes ams_current_material_text and keeps ams_current_has_material in step.
    void set_current_material_text(const char* text);

    /** @brief Set "Currently Loaded" subjects to default/empty state with guards */
    void set_current_loaded_defaults(bool write_header = true);

    /// Publish the loaded filament's swatch: its colours and finish name
    /// first, then its colour, whose observers repaint from all three.
    void set_current_paint(uint32_t rgb, const std::string& multi_color_hexes = "",
                           const std::string& finish_name = "", bool translucent = false);

    /** @brief Sync clog detection meter subjects from system info */
    void sync_clog_meter_from_info(const AmsSystemInfo& info);

    /** @brief Publish the system-level buffer reading and note every reading in its trace */
    void sync_buffer_from_info(const AmsSystemInfo& info, int64_t now_ms);

    /** @brief Write one reading onto the buffer_* subjects */
    void publish_buffer_reading(const BufferReading& r);

    /**
     * @brief Sync the endless-spool status subjects from a backend's capabilities.
     *
     * Main thread only (it writes subjects). Called from sync_from_backend(),
     * which the EVENT_STATE_CHANGED handler already marshals through
     * helix::ui::queue_update().
     *
     * @param backend Active primary backend; nullptr resets the row to Hidden.
     * @param total_slots The lane count of the sync's reading, which names the chip's lanes.
     */
    void sync_endless_spool_from_backend(AmsBackend* backend, int total_slots);

    /** @brief Set up observer on HumiditySensorManager dryer humidity subject */

    AmsState();
    ~AmsState();

    /**
     * @brief Handle an event from the backend
     * @param event Event name
     * @param data Event data
     */
    void on_backend_event(const std::string& event, const std::string& data);

    /// @name sync_from_backend() steps, in the order it runs them. Main thread
    /// only; @p backend is the primary backend and never null.
    /// @{
    /// Type, action, operation phase, system name and logo, current slot/tool.
    /// Every backend-derived subject back to its init_subjects() value.
    void reset_backend_subjects();
    void sync_system_subjects(const AmsSystemInfo& info);
    /// The pending target slot and the toolchange line's tool, color and visibility, from
    /// one rule whether the backend or the sidebar names the target. @p tool is the tool
    /// the firmware names, -1 to take the lane's mapped tool.
    void publish_pending_target(const AmsSystemInfo& info, int slot, int tool);
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    /// The spool assigned to the next load (AmsSystemInfo::pending_spool_id),
    /// and its countdown while the firmware holds it for a limited time.
    void sync_next_load(const AmsSystemInfo& info);
    void refresh_next_load_text();
#endif
    /// Push or drop the AMS tool topology in ToolState.
    void sync_tool_topology(AmsBackend* backend, const AmsSystemInfo& info);
    /// Heat-blocked and can-cancel subjects, and the swap preheat latch on a
    /// shared-heater swap.
    void sync_shared_heater(AmsBackend* backend, const AmsSystemInfo& info);
    /// Every backend's lane_records_ready() over a live connection. Main thread.
    [[nodiscard]] bool lane_records_ready() const;
    void sync_lane_records_ready();
    /// filament_loaded, the runout indicator's edge state, and the unload grace.
    void sync_filament_runout(const AmsSystemInfo& info);
    /// The bypass subjects, the bypass edge, and the external spool subjects.
    void sync_bypass(AmsBackend* backend, const AmsSystemInfo& info);
    /// ams_feeder_open from the backend's frame-side feeder, 0 without one.
    void sync_feeder(AmsBackend* backend);
#if HELIX_HAS_PATH_SENSORS
    /// path_sensors(), path_truth() and their subjects; arms the recheck a pending conflict
    /// needs to cross its window without another status frame.
    void sync_path_sensors(AmsBackend* backend, const AmsSystemInfo& info);
#endif
    /// Bump tool_map_version when the physical or applied routing moved; true when it did.
    bool sync_tool_routing(AmsBackend* backend, const AmsSystemInfo& info);
    /// On a backend whose lane record is a lane's only identity, tell it when
    /// a lane goes from holding filament to empty, with the Keep Spool Info on
    /// Eject setting (AmsBackend::lane_emptied()). A backend with an active
    /// ILaneEmptySettle hears of it once the lane has read empty for the whole
    /// settle with Klipper ready; readings while Klipper is not ready are no edge.
    void sync_lanes_emptied(AmsBackend* backend, const AmsSystemInfo& info);
    /// Tell the lane edit listener of each registry spool @p backend took off a lane by
    /// itself (AmsBackend::take_dropped_local_links()).
    void report_dropped_local_links(AmsBackend& backend);
    /// The settle ended: tell the backend about each lane that still reads
    /// empty. With Klipper not ready, re-arms the lanes instead.
    void finish_lanes_emptied();
    /// Forget the lanes waiting out the settle and cancel its timer, for a
    /// backend that no longer asks for one.
    void drop_lanes_emptying();
    /// Mark each lane waiting out the settle as holding filament again, then
    /// drop it, so the next ready frame that reads it empty is a fresh edge
    /// with a full settle. Klipper is not ready: its readings are no lane truth.
    void rearm_lanes_emptying();
    /// Per-unit temperature, humidity and environment-indicator subjects.
    void sync_unit_environment(AmsBackend* backend, const AmsSystemInfo& info);
    /// Link a primary-backend lane to the Spoolman spool its tag names, when
    /// TagSpoolLinkTracker says the tag has just appeared there: look the spool
    /// up, then link it or report that it does not exist.
    void sync_tag_spool_link(AmsBackend& backend, int slot_index, const SlotInfo& slot);
    void finish_tag_spool_link(int slot_index, int spool_id, const std::optional<SpoolInfo>& spool);
    /// Link a primary-backend lane to the spool its firmware names for it
    /// (IFirmwareSpoolLink), once Spoolman has described that spool.
    void sync_firmware_spool_link(AmsBackend& backend, int slot_index);
    void finish_firmware_spool_link(int slot_index, int spool_id,
                                    const std::optional<SpoolInfo>& spool);
    /// Ask Spoolman for the spool @p tracker wants on the lane, and hand the
    /// answer to @p finish on the main thread. @p lane_spoolman_id is what the
    /// lane is linked to now; @p source names who asked, for the log.
    void look_up_wanted_spool(helix::ams::TagSpoolLinkTracker AmsState::*tracker, int slot_index,
                              int spool_id, int lane_spoolman_id, const char* source,
                              void (AmsState::*finish)(int, int, const std::optional<SpoolInfo>&));
    /// The spool the lane's seated tag resolved to on this insert, starting
    /// its lookup if none ran; stores a pick that waited for that answer.
    /// @p reads_uid is false for an empty lane and for one whose tag names its
    /// spool itself, which have no UID to pair. nullopt with no store, no seated
    /// tag, or no answer yet.
    std::optional<int> sync_tag_pairing(AmsBackend& backend, int slot_index, bool reads_uid);
    /// Hold the pairing of lane @p slot_index's tag @p uid back for the user's answer when
    /// the tag is paired with another spool than @p spool_id.
    /// False: the pairing is to be stored now.
    bool hold_tag_move(int slot_index, const std::string& uid, int spool_id);
    /// Store the pairing of @p uid with @p spool_id, and settle the tracker
    /// with the store's answer.
    void store_tag_pairing(int slot_index, const std::string& uid, int spool_id);
    /// The write behind store_tag_pairing() and restore_tag_pairing().
    void write_tag_pairing(int slot_index, const std::string& uid, int spool_id);
    /// Put lane @p slot_index's tag back to the pairing store_tag_pairing() replaced, if the lane
    /// still holds @p undone_spool and the tag still carries what that pairing wrote.
    void restore_tag_pairing(int slot_index, int undone_spool);
    /// Reset the slot subjects past @p total_slots.
    /// @return true when a slot subject changed
    bool clear_unused_slot_subjects(int total_slots);
    /// Warn once per slot count when the backend has more slots than subjects.
    void warn_if_slots_exceed_subjects(int total_slots);
    /// @}

    /**
     * @brief Write one primary-backend slot's per-slot subjects from @p slot
     *
     * The one per-slot derivation, shared by sync_from_backend() and
     * update_slot(). Main thread only.
     *
     * @return true when a value refresh_slots() re-reads changed, so the caller
     *         owes a slots_version bump
     */
    bool write_slot_subjects(AmsBackend& backend, int slot_index, const SlotInfo& slot);

    /// Publish @p slot's card name (helix::slot_card_name() with the cached
    /// Spoolman identity) into @p subject, cut on a UTF-8 boundary to fit.
    /// @return whether the subject changed
    static bool write_slot_name(lv_subject_t* subject, size_t buf_size, const SlotInfo& slot);

    /**
     * @brief Probe for ACE via REST endpoint
     *
     * Makes an async REST call to /server/ace/info. If successful,
     * creates ACE backend via lv_async_call to maintain thread safety.
     *
     * @param api IMoonrakerAPI instance for REST calls
     * @param client helix::IMoonrakerClient instance for the backend
     */
    void probe_ace(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    /**
     * @brief Create and start ACE backend
     *
     * Called on main thread after successful ACE probe.
     * Must be called from LVGL thread context.
     *
     * @param api IMoonrakerAPI instance
     * @param client helix::IMoonrakerClient instance
     */
    void create_ace_backend(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    /// Backend-0 slot subject from @p subjects with @p lifetime set to
    /// get_subjects_lifetime(); nullptr and an empty token out of range.
    lv_subject_t* slot_subject(int slot_index, SubjectLifetime& lifetime,
                               helix::Subject (&subjects)[kMaxSlots]);

    AmsBackendRegistry registry_;
    uint64_t backend_generation_ = 0; ///< backend_generation()
    helix::PendingToolMapRestore pending_tool_map_restore_;
    bool initialized_ = false;

    // Moonraker API for Spoolman integration
    IMoonrakerAPI* api_ = nullptr;
    int last_synced_spoolman_id_ = 0; ///< Spool sent for the current load; reset on each load

    /// Which primary-backend lanes should be linked to the spool their tag names.
    helix::ams::TagSpoolLinkTracker tag_link_tracker_;
    /// The same for the spool their firmware names. The backend decides when a
    /// lane follows it, so this one only paces the lookups.
    helix::ams::TagSpoolLinkTracker firmware_link_tracker_;
    /// Tag UID pairings, and the store they come from (null: none).
    helix::ams::SpoolTagPairingTracker tag_pairing_tracker_;
    /// A pairing move waiting for the user, per lane.
    struct TagMove {
        std::string uid;
        int from = 0;
        int to = 0;
        bool asked = false;
    };
    std::unordered_map<int, TagMove> tag_moves_;
    /// The pairing the last user pick on a lane replaced (0: none), for undo_slot_edit().
    struct TagUndo {
        std::string uid;
        int prior = 0;
        int pick = 0;
    };
    std::unordered_map<int, TagUndo> tag_undos_;
    int undoing_slot_ = -1;
    std::shared_ptr<helix::ams::ISpoolTagPairings> tag_pairings_;
    /// Bumped with each store set, so an answer from the store before (another
    /// printer's Spoolman) is dropped.
    unsigned tag_pairings_generation_ = 0;

    /// Resolved (slot, loaded) identity behind the "Currently Loaded" card.
    /// Backend status frames arrive several times a second and each one re-runs
    /// sync_current_loaded_from_backend(), so only a change of this pair is
    /// worth a log line.
    int last_synced_loaded_slot_ = -1;
    bool last_synced_filament_loaded_ = false;

    /// S5+S7 store subset shared by both commit_external_spool_edit arms:
    /// persist non-empty records, erase empty ones (kills empty
    /// assigned=true records).
    void apply_external_spool_store(const SlotInfo& info,
                                    SlotEditOrigin origin = SlotEditOrigin::Automatic);

    /// Clear Moonraker's active spool only while it is @p spool_id: an unlink
    /// takes back its own spool, never one something else made active since.
    void clear_active_spool_if(int spool_id);

    /// Whether the external spool is what feeds the toolhead: no filament
    /// system, the bypass engaged, or no lane loaded.
    bool external_spool_feeds() const;

    /// S6 — drop the replaced link's identity-cache entry when the external
    /// spool's Spoolman link changes (mirrors commit_slot_edit's original-vs-
    /// edited guard).
    void invalidate_stale_external_identity(const SlotInfo& info);

    // Subject manager for automatic cleanup
    SubjectManager subjects_;

    /// Expires the setters that marshal themselves to the main thread. Declared
    /// after `subjects_` so reverse-order member destruction invalidates it
    /// before the subjects it protects; also invalidated by deinit_subjects(),
    /// which is the teardown that actually happens on a live instance between
    /// tests (#1165, #1146).
    helix::AsyncLifetimeGuard async_lifetime_;

    helix::Subject backend_count_{};
    helix::Subject ams_data_revision_{};
    helix::Subject ams_operation_ignored_{};

    // System-level subjects
    helix::Subject ams_type_{};
    helix::Subject ams_is_tool_changer_{};
    helix::Subject ams_nozzle_heat_blocked_{};
    helix::Subject ams_can_cancel_{};
    helix::Subject ams_hidden_operation_{};
    helix::Subject ams_lane_records_ready_{};
    /// commit_slot_edit()'s last result, for take_slot_edit_result().
    std::optional<std::pair<int, AmsError>> last_slot_edit_;
    LaneEditListener lane_edit_listener_;
    TagMoveListener tag_move_listener_;
    AmsError commit_slot_edit_unrecorded(int slot_index, const SlotInfo& original,
                                         const SlotInfo& info);
    /// The mounted tool last seen on a shared-heater backend, -2 before any.
    int shared_heater_tool_ = -2;
    helix::Subject ams_is_filament_system_{};
    helix::Subject ams_action_{};
    /// Copy of ams_action_ for readers off the main thread. Every write to the
    /// subject updates it.
    std::atomic<AmsAction> action_mirror_{AmsAction::IDLE};
    /// Deadline of the hold_optimistic_action() in force. Main thread only.
    std::optional<std::chrono::steady_clock::time_point> optimistic_action_until_;
    /// Granular load/unload sub-phase (-1=none, 0=Home, 1=Select, 2=Heat,
    /// 3=Move). Snapmaker U1 only; registered with subjects_.
    helix::Subject ams_operation_phase_{};
    /// AmsSystemInfo::operation_steps_revision. Registered with subjects_.
    helix::Subject ams_operation_steps_revision_{};
    /// 1 while an active op's phase-progress feed has stalled (~8s) so the frozen
    /// live-temp number should read as "Working…"; 0 otherwise. AD5X IFS only.
    /// Registered with subjects_.
    helix::Subject ams_operation_indeterminate_{};
    helix::Subject toolchange_step_{}; ///< current narration phase index (-1 = none/idle)
    /// Active toolchange operation for the narration router to resolve a phase
    /// index without a sidebar pointer. Defaults to a swap (most common case).
    std::atomic<StepOperationType> active_step_operation_{StepOperationType::LOAD_SWAP};
    /// Highest phase index published since the current operation began. Guards
    /// toolchange_step_ against firmware that narrates one phase more than once
    /// per operation (AFC wipes before AND after the kick). -1 = no phase yet.
    int narration_phase_high_water_{-1};
    helix::Subject current_slot_{};
    helix::Subject pending_target_slot_{};
    helix::Subject ams_current_tool_{};
    helix::Subject filament_loaded_{};
    helix::Subject filament_runout_{};
    /// Edge tracking behind `ams_filament_runout`. `AmsSystemInfo::filament_runout`
    /// is a LEVEL on some backends and a sticky latch on at least one (the CFS
    /// mirrors `box.filament_useup`, which is only ever cleared by a successful
    /// extrude, not by the print ending), so the level alone cannot say whether a
    /// runout happened during THIS job. sync_from_backend() therefore looks for a
    /// false->true transition seen while a job was running, not for the level.
    /// All three are main-thread state, reset by clear_backends().
    ///
    /// Last raw level, for edge detection.
    bool prev_backend_runout_{false};
    /// A rising edge was seen while the job was PRINTING or PAUSED, and the
    /// episode it belongs to is not over. This is what makes the indicator
    /// legitimate.
    bool runout_edge_armed_{false};
    /// Previous PAUSED-ness, so a PAUSED->anything-else transition (the user
    /// resumed or cancelled) can end the episode. Needed because the arm is
    /// usually made while PRINTING, one frame before the firmware's pause lands
    /// — "not paused" therefore cannot mean "disarm" on its own.
    bool runout_prev_paused_{false};
    /// Previous any_bypass_active(), so sync_from_backend() can bump
    /// slots_version on the edge. Bypass moves no slot, so nothing else in the
    /// slot-delta scan notices it, and the pre-print filament check would keep
    /// serving a stale result.
    bool last_bypass_active_{false};
    /// Unload grace and per-slot unload stamps, behind their own leaf mutex.
    RunoutGrace runout_grace_;
    /// prev_backend_runout_ has no meaning yet, so the first sample seeds it
    /// instead of counting as an edge — a flag that was already true when we
    /// connected (or when a backend was swapped in) describes no transition we
    /// witnessed. Same reasoning as AmsBackendAd5xIfs's head-switch edge gate.
    bool runout_level_seeded_{false};
    helix::Subject bypass_active_{};
    helix::Subject external_spool_color_{};
    /// External spool material name — string flavor of external_spool_color_.
    /// Pure reflector of get_external_spool_info(); mirrors the color subject's
    /// update sites so XML text bindings stay in lockstep with the color dot.
    helix::Subject external_spool_material_{};
    char external_spool_material_buf_[32]; // "PLA", "PETG-CF", ... fits comfortably
    helix::Subject supports_bypass_{};
    helix::Subject ams_slot_count_{};
    helix::Subject ams_cards_compact_{};
    helix::Subject ams_cards_env_line_{};
    helix::Subject ams_feeder_open_{};
    helix::Subject ams_path_sensor_count_{};
    helix::Subject ams_path_sensor_conflict_{};
#if HELIX_HAS_PATH_SENSORS
    helix::Subject ams_path_sensors_version_{};
    std::vector<PathSensor> path_sensors_;
    std::vector<PathSensor> path_truth_route_;
    PathTruth path_truth_;
    int path_truth_slot_ = -1;
    PathTruthTracker path_truth_tracker_;
    helix::ui::LvglTimerGuard path_truth_recheck_timer_;
#endif
    helix::Subject slots_version_{};
    helix::Subject tool_map_version_{};
    /// First-gate (port) filament-present flag for the ACTIVE tool (#991).
    /// 1 = filament present at the active tool's port/buffer sensor, 0 = absent.
    /// Auto-feed backends (Snapmaker U1) update this from the port sensor — NOT
    /// the toolhead motion sensor — so the runout dialog can gate Resume on the
    /// signal that flips true the moment a fresh spool is re-fed. Registered with
    /// subjects_. Defaults to 1 so non-auto-feed / unknown backends never gate
    /// Resume.
    helix::Subject active_tool_port_present_{};
    std::vector<int> last_tool_map_;
    /// Companion to last_tool_map_ for the APPLIED routing (get_tool_mapping()),
    /// which moves independently of the physical map on a backend that publishes
    /// both. Change-detection only; never read as routing itself.
    std::vector<int> last_applied_routing_; ///< Cached for change detection in sync_from_backend
    /// Per primary-backend lane, whether it last read as holding filament
    /// (unset until a status states it): the edge sync_lanes_emptied() acts on.
    std::vector<std::optional<bool>> lane_presence_seen_;
    /// Lanes that went from holding filament to empty, waiting out the
    /// backend's ILaneEmptySettle before it hears of it. A lane that reads
    /// filament again inside the settle never emptied.
    std::vector<int> lanes_emptying_;
    /// One-shot: fires finish_lanes_emptied() when the settle ends. One
    /// deadline for every lane waiting: a new empty edge restarts it for all.
    helix::ui::LvglTimerGuard lanes_emptied_timer_;

    /// Most recent backend-supplied operation detail (cached so the print-state
    /// observer can rerun the action-detail derivation without re-querying the
    /// backend). Updated from sync_from_backend() and set_action_detail().
    std::string last_operation_detail_;
    /// The backend refused commands through unit_link_refusal() at the last sync.
    bool last_unit_refused_ = false;
    std::optional<bool> last_selector_homed_;
    std::optional<AmsSystemInfo::BowdenTravel> last_bowden_travel_;

    /// fault_cause()'s held answer; cleared when the fault does.
    std::string fault_cause_;

    /// The stop reason standing when a filament operation started during the
    /// current pause; unset outside a pause and until one starts. A fault
    /// after that operation is its own, not the pause's.
    std::optional<std::string> stop_reason_before_op_;
    /// update_fault_cause() has seen the current pause, so an operation
    /// already running when it began is not one started in it.
    bool pause_seen_ = false;
    /// The action held the system at the last update_fault_cause().
    bool action_held_ = false;

    std::string last_narration_label_; ///< live toolchange narration phase label; top priority in
                                       ///< recompute_action_detail; cleared on IDLE
    /// Template id of the last phase apply_narration_phase_id() published or
    /// held; empty when the index came from set_narration_phase(). Cleared with
    /// the label.
    std::string narration_phase_id_;

    /// Write the action subject and its mirror. Reaching IDLE ends the
    /// operation, which drops the narration latch, label and phase index; every
    /// writer of the action goes through here so no path skips that.
    void publish_action(AmsAction action);

    /// The latched write behind set_narration_phase(); false when the latch
    /// swallowed @p index.
    bool publish_narration_phase(int index, const std::string& label);

    /// Observer that re-runs compute_action_detail() when PrinterState's
    /// print_state_enum subject changes, so the sidebar flips between
    /// "Idle" / "Printing" / "Paused" without waiting for the next backend sync.
    /// print_state_enum is a *static* PrinterState subject, so no
    /// SubjectLifetime token is required.
    ObserverGuard print_state_observer_;
    /// Re-runs compute_action_detail() when the print's stop reason lands, which
    /// can be after the pause, read from gcode_store.
    ObserverGuard stop_reason_observer_;

    /// On each klippy_state edge into READY, tells every backend Klipper is
    /// ready (on_klippy_ready()), and on a restart edge first ends its busy
    /// operation: a Klipper restart ends every firmware-side operation.
    ObserverGuard klippy_state_observer_;
    /// The klippy_state the observer last saw; -1 before its first fire.
    int last_klippy_state_ = -1;
    /// Whether klippy has been READY since the observer was installed. The
    /// subject starts at SHUTDOWN, so the session's first READY is the connect,
    /// not a restart.
    bool klippy_ready_seen_ = false;

    /// Wire (or rewire) klippy_state_observer_. Idempotent.
    void install_klippy_state_observer();

    /// Tells every backend the Moonraker connection dropped, on the edge out of
    /// CONNECTED: nothing sent before it will be answered.
    ObserverGuard connection_state_observer_;
    /// The connection state the observer last saw; -1 before its first fire.
    int last_connection_state_ = -1;
    /// The connection dropped after being up and has not come back. A lane
    /// edit then has no printer to write to, so commit_slot_edit() refuses it.
    bool connection_lost_ = false;
    /// Wire (or rewire) connection_state_observer_. Idempotent.
    void install_connection_state_observer();

    /// A narrated heat wait holds the bar on the heat step until the nozzle
    /// reaches the narrated temperature (see apply_narration_phase_id()). The
    /// observer watches the active extruder's temperature and ends the hold.
    bool heat_hold_ = false;
    /// The phase the heat wait interrupted (a firmware that names the lane
    /// before heating for it), published again once the nozzle is hot. Empty
    /// when the heat came first.
    std::string heat_resume_phase_id_;
    /// The temperature the narrated wait named.
    std::optional<int> heat_hold_target_deci_;
    ObserverGuard heat_hold_temp_observer_;
    /// Wire (or rewire) the heat-hold observer. Idempotent.
    void install_heat_hold_observer();
    /// Drop the hold without publishing anything.
    void clear_heat_hold();
    /// End the hold if the active extruder is within its preheat margin of the
    /// narrated temperature, and publish the phase it interrupted.
    void check_heat_hold();

    /// Re-formats the unit temperature readouts on a °C/°F switch.
    ObserverGuard temp_unit_observer_;

    /// Re-syncs the clog meter on FilamentSensorManager's motion signature.
    ObserverGuard motion_sensor_observer_;

    /// Re-syncs the clog meter when a print starts or ends: a motion sensor's
    /// empty reading is a jam only while one runs.
    ObserverGuard print_lifecycle_observer_;
    /// Wire (or rewire) print_lifecycle_observer_. Idempotent.
    void install_print_lifecycle_observer();

    /// Re-sync the clog meter from the active backend's snapshot, or from an
    /// empty one when there is no backend.
    void resync_clog_meter();

    /// Recompute the ams_action_detail subject from current AMS action +
    /// cached operation_detail + PrinterState print state.
    void recompute_action_detail();

    /// Take or drop fault_cause_ for the fault standing now; true when it moved.
    bool update_fault_cause();
    /// Note a filament operation starting during a pause (stop_reason_before_op_).
    void track_pause_operation(bool paused, AmsAction action, const char* stop_reason);

    /// Wire (or rewire) the print_state_observer_. Idempotent.
    void install_print_state_observer();

    /// Publish the already-initialized subjects under their XML names. Used by
    /// the init_subjects() re-entry path so register_xml=true still publishes
    /// after a first init that ran with register_xml=false. Registration only:
    /// subjects must already be initialized — no init_* here, a second init on a
    /// live subject orphans the observers bound since the first init. MUST mirror the registration
    /// list in init_subjects(): a name registered there must be registered here too.
    void register_xml_subject_names();

    /// The bypass record where AmsState keeps it (no backend holds it): the
    /// lane_data store, the record its last read found, and the poll. Main
    /// thread.
    std::unique_ptr<helix::ams::FilamentSlotOverrideStore> bypass_store_;
    std::optional<helix::ams::FilamentSlotOverride> bypass_record_read_;
    /// AmsState's own bypass store has answered a read since it opened.
    bool bypass_store_read_ = false;
    /// hand_bypass_record_to_holder() has finished for the current holder.
    bool bypass_handover_done_ = false;
    /// The record hand_bypass_record_to_holder() gave the holder, until the
    /// holder's own read shows it.
    std::optional<helix::ams::FilamentSlotOverride> bypass_handover_carried_;
    /// The holder's lane_record_reads() when the carried record was last
    /// published: one more publish per holder read until it shows.
    uint64_t bypass_handover_published_at_ = 0;
    /// A user write ended a pending move; AmsState's copy goes once the
    /// holder's read shows bypass_superseded_by_ (nullopt: a clear).
    bool bypass_supersede_pending_ = false;
    std::optional<helix::ams::FilamentSlotOverride> bypass_superseded_by_;
    /// reclaim_orphaned_bypass_record() has run for this connection.
    bool bypass_reclaim_done_ = false;
    /// reclaim_orphaned_bypass_record() has copied a record this connection.
    bool bypass_reclaim_taken_ = false;
    /// Advanced by every restart_bypass_reads(): a read or reclaim sent on an
    /// earlier connection is not filed.
    uint64_t bypass_connection_generation_ = 0;
    helix::ams::UnclaimedToolheadPromptGate unclaimed_toolhead_gate_;
    /// The primary backend's startup frames have had their grace period.
    bool unclaimed_toolhead_grace_over_ = false;
    helix::ui::LvglTimerGuard unclaimed_toolhead_grace_timer_;

    /// What start_legacy_spool_import() read, and which halves are written.
    struct LegacyImport {
        std::string printer_id;
        std::string file_path;
        nlohmann::json file;
        bool file_unreadable = false; ///< The file exists but did not parse, so it stays owed
        std::optional<std::map<int, int>> tool_spools;
        bool db_key_seen = false;
        /// The Moonraker key's value as read.
        nlohmann::json db_value;
        bool tools_done = false;
        /// Links not yet written: a refused or failed write, or a tool with no
        /// lane to take it. The 1.0 copies keep these for the next connect.
        std::map<int, int> owed;
        /// Tool writes dispatched whose outcome has not landed.
        int awaiting = 0;
        /// Told to each write's waiter, so one from an earlier connect is ignored.
        uint64_t generation = 0;
        std::optional<SlotInfo> bypass;
        bool bypass_parked = false;
        bool bypass_done = false;
    };
    LegacyImport legacy_import_;
    uint64_t legacy_import_generations_ = 0;
    bool bypass_read_in_flight_ = false;
    /// A read was asked for while one was out.
    bool bypass_read_again_ = false;
    /// Advanced by every write of the bypass record: a read started before
    /// the latest write is discarded rather than filed over it.
    uint64_t bypass_write_generation_ = 0;
    helix::ui::LvglTimerGuard bypass_poll_;

    // String subjects (need buffers)
    helix::Subject ams_action_detail_{};
    // Sized for the longest known translated composition any producer hands
    // this subject: the CFS load-failure verdict message
    // (AmsBackendCfs::phase_verdict_message), worst case ru at 364 bytes, with
    // margin for future translation growth. That is a floor, not a ceiling:
    // some producers (AFC's message.message) forward a raw firmware string
    // with no length bound at all, so recompute_action_detail() truncates on
    // a UTF-8 boundary before the copy rather than relying on this size alone.
    char action_detail_buf_[512];
    helix::Subject ams_system_name_{};
    // Holds a translated generic name (ru "Tool Changer" is 39 bytes); the sync
    // cuts a longer one on a UTF-8 boundary.
    char system_name_buf_[64];
    helix::Subject ams_system_logo_{};
    char system_logo_buf_[64];
    helix::Subject ams_system_has_logo_{};
    helix::Subject ams_system_logo_color_{};

    /// Endless-spool status: kind as int, sentence as string. See the accessors.
    /// The buffer holds two translated lines; German and Russian restriction
    /// texts are the long ones, and Cyrillic costs ~2 bytes a character, hence
    /// 384 rather than the 64 used elsewhere.
    helix::Subject ams_endless_state_{};
    helix::Subject ams_endless_text_{};
    char ams_endless_text_buf_[384];
    helix::Subject ams_endless_chip_shown_{};
    helix::Subject ams_endless_chip_text_{};
    char ams_endless_chip_text_buf_[helix::printer::kEndlessChipTextMax + 1];
    helix::Subject ams_endless_chip_tone_{};
    helix::Subject ams_endless_chip_compact_{};
    helix::Subject ams_endless_spool_switchable_{};
    helix::Subject ams_endless_spool_on_{};

    /// 1 while a backend is present; see get_has_device_ops_subject().
    helix::Subject ams_has_device_ops_{};

    // Tool change progress (AFC multi-color prints)
    helix::Subject toolchange_visible_{};        // 1 when swaps expected, 0 otherwise
    helix::Subject ams_current_toolchange_{};    // 0-based current toolchange index (-1=none)
    helix::Subject ams_number_of_toolchanges_{}; // Total expected toolchanges
    helix::Subject toolchange_text_{};           // "2 / 5" formatted display
    char toolchange_text_buf_[32]{};
    // The lane the change under way is loading (pending_target_slot): its tool and color.
    helix::Subject toolchange_next_text_{}; // "T3", "" when no tool is named or mapped
    char toolchange_next_text_buf_[16]{};
    helix::Subject toolchange_next_color_{}; // 0xRRGGBB
    helix::Subject toolchange_next_shown_{}; // 1 while toolchange_next_text_ names a tool
    helix::Subject ams_next_load_spool_{};   // Spoolman id the next load takes, 0 for none
    helix::Subject ams_next_load_text_{};    // "Next load: #12 PLA (4:32)"
    // Translated, with a Spoolman material: ru "Следующая загрузка: #12345 PLA+ Silk
    // (14:59)" is 61 bytes.
    char ams_next_load_text_buf_[96]{};
    helix::Subject ams_next_load_text_short_{}; // The same line without the material
    char ams_next_load_text_short_buf_[64]{};
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    int64_t next_load_expires_at_ = 0; // Wall-clock seconds; 0 when it does not expire
    helix::ui::LvglTimerGuard next_load_tick_;
#endif

    // Filament path visualization subjects
    helix::Subject path_topology_{};
    helix::Subject path_filament_segment_{};
    helix::Subject path_lane_motion_{};
    helix::Subject path_bowden_progress_{};

    // Dryer subjects (for AMS systems with integrated drying)
    helix::Subject dryer_supported_{};
    helix::Subject dryer_active_{};
    helix::Subject dryer_current_temp_{};
    helix::Subject dryer_target_temp_{};
    helix::Subject dryer_remaining_min_{};
    helix::Subject dryer_progress_pct_{};
    int dryer_mirror_unit_ = 0; ///< Unit whose dryer state the scalar subjects mirror

    // Dryer text subjects (need buffers)
    helix::Subject dryer_current_temp_text_{};
    char dryer_current_temp_text_buf_[16];
    helix::Subject dryer_target_temp_text_{};
    char dryer_target_temp_text_buf_[16];
    helix::Subject dryer_time_text_{};
    char dryer_time_text_buf_[32];

    // Dryer modal editing subjects (user-adjustable values)
    helix::Subject modal_target_temp_{};  ///< Modal's target temp in °C (raw int subject)
    helix::Subject modal_duration_min_{}; ///< Modal's duration in minutes (raw int subject)

    ClogInputs clog_inputs_;

    // Clog detection meter subjects
    /// Buffer reading traces, keyed by unit position, -1 for the system-level reading.
    std::map<int, BufferTrace> buffer_traces_;

    helix::Subject buffer_present_{};    // 0/1: a proportional reading exists (widget gate)
    helix::Subject buffer_slider_{};     // 0/1: it has a set point, so the slider draws
    helix::Subject buffer_bias_pct_{};   // -100 expanded .. +100 compressed; 0 for a fill gauge
    helix::Subject buffer_status_{};     // ClogMeterStatus of the reading
    helix::Subject buffer_gauge_{};      // BufferGauge: 0 bias, 1 fill
    helix::Subject buffer_value_pct_{};  // fill gauge: the pressure, 0..100
    helix::Subject buffer_target_pct_{}; // fill gauge: the set point, -1 without one
    helix::Subject buffer_label_{};      // "FPS" / "Sync"
    // The buffer texts render translated and the subject truncates by bytes:
    // ja "バッファー" is 15 bytes, ru "Нейтрален" 18, ru "Цель достигнута" 29.
    char buffer_label_buf_[32]{};
    helix::Subject buffer_value_text_{}; // "32%", "-45%", "Pressure: 32%"
    char buffer_value_text_buf_[48]{};
    helix::Subject buffer_short_text_{}; // "32%", "-45%": the number alone, for narrow surfaces
    char buffer_short_text_buf_[48]{};
    helix::Subject
        buffer_lean_text_{}; // "Running tight" / "Balanced", or "At target" / "Above target"
    char buffer_lean_text_buf_[48]{};
    helix::Subject buffer_target_text_{}; // "target 50%" where a set point is known
    char buffer_target_text_buf_[48]{};

    helix::Subject
        clog_meter_mode_{}; // ClogMeterMode: 0=none, 1=encoder, 2=flowguard, 3=buffer, 4=motion
    helix::Subject clog_meter_value_{};   // 0-100 (encoder/afc) or -100..+100 (flowguard)
    helix::Subject clog_meter_warning_{}; // 0=ok, 1=warning
    helix::Subject clog_meter_status_{};  // ClogMeterStatus: 0=ok, 1=warning, 2=fault
    helix::Subject clog_meter_safe_{};    // 1 = nothing to report (clog_meter_is_safe)
    helix::Subject clog_meter_mode_text_{};
    // Mode names render translated: ru "Засор: вручную" is 24 bytes before the
    // NUL, es "Obstrucción automática" the same. Undersized buffers truncate
    // mid-codepoint, silently.
    char clog_meter_mode_text_buf_[32]{};
    helix::Subject clog_meter_danger_pct_{};  // 0-100, where danger zone starts
    helix::Subject clog_meter_peak_pct_{};    // 0-100, peak-hold marker position
    helix::Subject clog_meter_peak_lo_pct_{}; // 0-100, the symmetrical mode's low-end peak
    helix::Subject clog_meter_center_text_{}; // Enhanced center display
    char clog_meter_center_text_buf_[32]{};
    helix::Subject clog_meter_label_left_{}; // Left endpoint label
    // Endpoint labels render translated: ru "СПУТЫВАНИЕ" is 20 bytes.
    char clog_meter_label_left_buf_[24]{};
    helix::Subject clog_meter_label_right_{}; // Right endpoint label
    char clog_meter_label_right_buf_[24]{};
    helix::Subject clog_meter_note_kind_{}; // helix::ui::ClogNote; 0 hides the note line
    helix::Subject clog_meter_note_text_{};
    char clog_meter_note_text_buf_[96]{}; // a firmware-supplied trip reason, or a translated phrase
    helix::Subject clog_meter_revision_{}; // bumped by every clog meter sync

    // Currently Loaded display subjects (reactive binding for "Currently Loaded" card)
    helix::Subject current_material_text_{};
    // Holds a full filament identity — brand, Spoolman filament name and
    // material concatenated. lv_subject_set_string() truncates with
    // lv_strlcpy and reports nothing, so an undersized buffer clips the label
    // silently; real Spoolman names run past 50 characters on their own.
    char current_material_text_buf_[128];
    helix::Subject current_slot_text_{};
    char current_slot_text_buf_[64];
    helix::Subject current_weight_text_{};
    char current_weight_text_buf_[32];
    helix::Subject current_has_weight_{};
    helix::Subject current_has_material_{};
    helix::Subject current_color_{};
    helix::Subject current_colors_{};
    char current_colors_buf_[128];
    helix::Subject current_finish_{};
    char current_finish_buf_[16];
    helix::Subject current_translucent_{};
    helix::Subject current_fill_pct_{};

    // Per-slot subjects (color, status, remaining filament)
    helix::Subject slot_colors_[kMaxSlots]{};
    helix::Subject slot_statuses_[kMaxSlots]{};
    helix::Subject slot_remaining_[kMaxSlots]{}; // string: "52m" or "432g" or ""
    char slot_remaining_buf_[kMaxSlots][16];     // buffers for remaining strings
    helix::Subject slot_drying_[kMaxSlots]{};    // int: helix::printer::ZoneDryingState
    helix::Subject
        slot_materials_[kMaxSlots]{};        // string: "PLA", "PETG", … or "" (last synced type)
    char slot_materials_buf_[kMaxSlots][24]; // buffers for material strings (holds "PETG-CF" etc.)
    helix::Subject slot_names_[kMaxSlots]{}; // string: slot card spool name, or ""
    char slot_names_buf_[kMaxSlots][kSlotNameBufSize];
    helix::Subject slot_fills_[kMaxSlots]{};  // int: fill percent 0-100, -1 = unknown/no-data
                                              // (SlotInfo::display_fill_pct encoding)
    helix::Subject slot_paints_[kMaxSlots]{}; // int: SlotInfo::paint_key()
    /// Each slot's mapped_tool followed by its lane_tools, as last written: a slot whose tools
    /// moved bumps the slots version, which the tool badges follow.
    std::vector<int> slot_tool_keys_[kMaxSlots];

    // Per-slot LIVE state subjects — the panel observes these to redraw the path
    // and active-lane highlight in real time as Moonraker sensor data arrives.
    // Updated alongside slot_colors_/slot_statuses_ in the status-sync path.
    helix::Subject slot_segments_[kMaxSlots]{};         // int: PathSegment enum value
    helix::Subject slot_toolhead_present_[kMaxSlots]{}; // int: 0/1 per-slot toolhead sensor
    helix::Subject slot_active_loaded_[kMaxSlots]{};    // int: 0/1 firmware seated & loaded
    helix::Subject slot_lane_states_[kMaxSlots]{};      // int: helix::ui::LaneState (classify_lane)
    helix::Subject slot_has_error_[kMaxSlots]{};        // int: 0/1 BLOCKED or carries a SlotError
    helix::Subject slot_error_severity_[kMaxSlots]{};   // int: SlotError::Severity (INFO when none)
    int slot_overflow_warned_total_ = 0; // slot count the overflow warning last named

    // Per-unit environment subjects (CFS temp/humidity)
    helix::Subject unit_temp_[kMaxUnits]{};         // int: tenths of C (270 = 27.0C), 0 = no data
    helix::Subject unit_humidity_[kMaxUnits]{};     // int: percentage, 0 = no data
    helix::Subject unit_absent_[kMaxUnits]{};       // int: 1 = AmsUnit::absent
    helix::Subject unit_logo_color_[kMaxUnits]{};   // int: 1 = the unit's logo is full-color art
    helix::Subject unit_disconnected_[kMaxUnits]{}; // int: 1 = present but !connected
    // int: 1 = the unit set_viewed_unit() names is disconnected
    helix::Subject viewed_unit_disconnected_{};
    // int: 1 = units exist and every present one is disconnected
    helix::Subject all_units_disconnected_{};
    int viewed_unit_ = -1;
    void publish_viewed_unit_disconnected(const AmsSystemInfo* info);

    // Unit paging (set_unit_page)
    helix::Subject ams_unit_view_active_{};
    helix::Subject ams_page_count_{};
    helix::Subject ams_page_current_{};
    helix::Subject ams_page_has_prev_{};
    helix::Subject ams_page_has_next_{};
    helix::Subject ams_page_unit_name_{};
    char page_unit_name_buf_[48]{};
    helix::Subject ams_page_unit_logo_{};
    char page_unit_logo_buf_[64]{};
    helix::Subject ams_page_has_logo_{};
    helix::Subject ams_page_unit_logo_color_{};

    /// Which units' dryers ran at the last sync, one character per unit position.
    std::string units_drying_signature_;
    helix::Subject ams_units_dryer_version_{};

    // Per-unit environment indicator display subjects (formatted text for XML binding)
    static constexpr int kEnvIndTextBufSize = 16;
    static constexpr int kEnvIndDryingBufSize = 32;

    helix::Subject env_ind_temp_text_[kMaxUnits]{};
    char env_ind_temp_text_buf_[kMaxUnits][kEnvIndTextBufSize]{};
    helix::Subject env_ind_humidity_text_[kMaxUnits]{};
    char env_ind_humidity_text_buf_[kMaxUnits][kEnvIndTextBufSize]{};
    helix::Subject env_ind_visible_[kMaxUnits]{};
    helix::Subject env_ind_humidity_[kMaxUnits]{};        // int: tenths of %RH, -1 = no reading
    helix::Subject env_ind_humidity_status_[kMaxUnits]{}; // 0=ok, 1=warn, 2=danger
    helix::Subject env_ind_humidity_visible_[kMaxUnits]{};
    helix::Subject env_ind_drying_active_[kMaxUnits]{};
    helix::Subject env_ind_drying_text_[kMaxUnits]{};
    char env_ind_drying_text_buf_[kMaxUnits][kEnvIndDryingBufSize]{};

    // Always-off placeholders for units past kMaxUnits (see
    // env_indicator_subject_names). Written once at init and never again.
    helix::Subject env_ind_off_flag_{};
    helix::Subject env_ind_off_text_{};
    char env_ind_off_text_buf_[kEnvIndTextBufSize]{};

    // Detail-view env indicator mirror subjects (reflect detail_env_unit_)
    helix::Subject env_ind_detail_temp_text_{};
    char env_ind_detail_temp_text_buf_[kEnvIndTextBufSize]{};
    helix::Subject env_ind_detail_humidity_text_{};
    char env_ind_detail_humidity_text_buf_[kEnvIndTextBufSize]{};
    helix::Subject env_ind_detail_humidity_{};
    helix::Subject env_ind_detail_humidity_status_{};
    helix::Subject env_ind_detail_humidity_visible_{};
    helix::Subject env_ind_detail_visible_{};
    helix::Subject env_ind_detail_drying_active_{};
    helix::Subject env_ind_detail_drying_text_{};
    char env_ind_detail_drying_text_buf_[kEnvIndDryingBufSize]{};
    int detail_env_unit_ = 0;

    /// One unit's environment indicator, ready to publish.
    struct UnitEnvIndicator {
        std::string temp_text;
        std::string humidity_text;
        int humidity_x10 = -1;   // tenths of %RH, -1 = no reading
        int humidity_status = 0; // 0=ok, 1=warn, 2=danger
        bool humidity_visible = false;
        bool visible = false;
        bool drying_active = false;
        std::string drying_text;
    };

    /// The single computation behind both the per-unit ams_env_ind_<n>_* subjects
    /// and the detail mirror.
    static UnitEnvIndicator compute_unit_env_indicator(AmsBackend* backend, const AmsUnit& unit);
    void publish_unit_env_indicator(int idx, const UnitEnvIndicator& indicator);

    /// Publish the detail_env_unit_'s indicator into the ams_env_ind_detail_*
    /// subjects, computed from @p info directly so any unit index works. A null
    /// backend or info publishes the empty indicator.
    void mirror_detail_env_subjects(AmsBackend* backend, const AmsSystemInfo* info);
};

} // namespace helix
