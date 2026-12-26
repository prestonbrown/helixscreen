// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_HAS_IFS

#include "ad5x_status_parse.h"
#include "ams_insert_signals.h"
#include "ams_print_routing.h"
#include "ams_step_model.h"
#include "ams_subscription_backend.h"
#include "ams_unit_link.h"
#include "error_event.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "firmware_lane_writer.h"
#include "slot_registry.h"
#include "vendor_state_push.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace helix {

class Ad5xIfsTestAccess;

/// AMS backend for FlashForge Adventurer 5X IFS (Intelligent Filament Switching).
///
/// IFS is a 4-lane filament switching system controlled by a separate STM32 MCU.
/// Two firmware surfaces drive it, and this backend speaks whichever the
/// printer publishes:
///
///   - ZMOD (ghzserg/zmod), via zmod_ifs.py — Adventurer5M.json polling,
///     GET_ZCOLOR / IFS_STATUS scraping, the lessWaste/bambufy plugin
///     save_variables, and the INSERT_PRUTOK_IFS / _IFS_REMOVE_CURRENT_PRUTOK
///     macro family.
///   - The standalone IFS module (the drop-in extracted from zmod; ships in
///     Forge-X) — first-class `ifs` + `ifs_materials` get_status() objects,
///     the `ifs_loaded` / `ifs_at_hub` save_variables the module's own macros
///     maintain, and the IFS_LOAD / IFS_UNLOAD / IFS_EJECT / IFS_SET_MATERIAL
///     / T0..T3 macro family. ifs_module_live_ latches on the first frame
///     carrying either object; from then on the module owns state and every
///     ZMOD-specific poll and write stands down.
///
/// === Stock zMod vs plugin variants (IMPORTANT for Moonraker visibility) ===
///
/// Stock zMod owns two Klipper objects, `zmod_ifs` and `zmod_color`, that hold
/// the authoritative per-channel state:
///   - zmod_ifs.ifs_data.get_port(port)         -> per-channel HUB presence switch
///   - zmod_ifs.get_ifs_sensor(port)            -> per-channel motion/stall sensor
///                                                 (located INSIDE the IFS, just
///                                                 after the hub — NOT at the toolhead)
///   - zmod_ifs.get_extruder_sensor()           -> toolhead filament switch
///   - zmod_ifs.get_prutok_type_from_config(p)  -> per-channel material string
///   - zmod_color.get_current_channel()         -> active channel (1-based)
///   - zmod_color.get_printer_data_detail()     -> hasMatlStation, indepMatlInfo, ...
///
/// These are `printer.lookup_object()`-only Python APIs. They are NOT exposed via
/// `get_status()`, so Moonraker (and therefore HelixScreen) cannot subscribe to
/// them directly. Stock zMod only gives Moonraker:
///   - filament_motion_sensor ifs_motion_sensor   (single boolean, post-hub)
///   - filament_switch_sensor head_switch_sensor  (toolhead)
///   - Adventurer5M.json                          (polled via Moonraker file API)
///
/// The lessWaste / bambufy plugins close this gap. They are effectively a
/// Moonraker exporter for zmod_ifs/zmod_color, publishing:
///   - filament_switch_sensor _ifs_port_sensor_{1-4}  per-port HUB presence
///     (wraps zmod_ifs.ifs_data.get_port)
///   - save_variables with <prefix>_colors, _types, _tools, _current_tool,
///     _external   (prefix = "less_waste" or "bambufy"; schema identical)
///   - _IFS_VARS gcode macro for atomic writes of the above
///
/// Plugin delta over stock zMod (via Moonraker):
///   (1) per-channel HUB presence as 4 separate booleans
///   (2) live tool->port mapping (16 slots)
///   (3) active tool index with push notifications
///   (4) bypass/external flag
///   (5) atomic, subscribable color+material updates
/// Everything else — including the toolhead switch — is shared with stock zMod.
///
/// === Sensor -> PathSegment mapping ===
///
///   head_switch_sensor        -> TOOLHEAD / NOZZLE (at toolhead)
///   _ifs_port_sensor_{1..4}   -> HUB               (per-channel, plugin only)
///   ifs_motion_sensor         -> OUTPUT            (post-hub, NOT toolhead;
///                                                   single boolean on stock zMod)
///
/// NOTE: `parse_head_sensor()` currently conflates `ifs_motion_sensor` with the
/// toolhead switch. That is a known simplification - motion at the hub does not
/// mean filament has reached the nozzle. Fixing this requires splitting a
/// hub_output presence from head_filament and updating
/// `system_info_.filament_loaded` + `detect_load_unload_completion()` accordingly.
/// Until then, `head_filament_ == false` is NOT evidence the toolhead is empty:
/// the motion sensor reads `filament_detected=false` on a lane that is loaded but
/// idle. Anything that needs an authoritative empty head must use the switch pair
/// `head_switch_seen_ && !head_switch_present_` instead - that is what the #1065
/// seated head-gate and the runout detector below both do.
///
/// Ports are 1-based (1..port_count()), slots are 0-based.
/// slot_to_port = slot + 1, port_to_slot = port - 1.
///
/// A plain IFS has four ports. An IFS Jacker joins two or more IFS units on
/// one bus and the firmware addresses them as one IFS with more channels; Z-Mod
/// publishes the count as `color_limit` on zmod_ifs and zmod_color, and every
/// lane command takes the port number past four unchanged. The slots are
/// grouped four to a unit ("IFS 1", "IFS 2", ...), one per physical IFS.
class AmsBackendAd5xIfs : public AmsSubscriptionBackend,
                          public helix::IStepOperation,
                          public helix::IPrintRouting,
                          public helix::IInsertSignals,
                          public helix::IUnitLink {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IStepOperation>()) {
            return static_cast<helix::IStepOperation*>(this);
        }
        if (tag == helix::type_tag<helix::IPrintRouting>()) {
            return static_cast<helix::IPrintRouting*>(this);
        }
        if (tag == helix::type_tag<helix::IInsertSignals>()) {
            return static_cast<helix::IInsertSignals*>(this);
        }
        if (tag == helix::type_tag<helix::IUnitLink>()) {
            return static_cast<helix::IUnitLink*>(this);
        }
        return AmsSubscriptionBackend::capability(tag);
    }

    /// The feeder's port reading, once one has been seen (zmod_ifs.Ports or the
    /// plugin's per-port sensors). nullopt until then: stock ZMOD publishes no
    /// port reading, and a port that has said nothing is unknown, not empty.
    /// Filament at the toolhead never enters into it.
    [[nodiscard]] std::optional<bool> slot_insert_presence(int slot_index) const override;

    /// This backend has no tag reader to wait on.
    [[nodiscard]] InsertIdentity slot_insert_identity(int slot_index) const override;

    AmsBackendAd5xIfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendAd5xIfs() override;

    static constexpr int kDefaultPorts = helix::ad5x::kDefaultPorts;
    static constexpr int kMaxPorts = helix::ad5x::kMaxPorts;
    static constexpr int kToolMapSize = helix::ad5x::kToolMapSize;
    static constexpr int kUnmappedPort = helix::ad5x::kUnmappedPort;

    /// HelixScreen's own lane records (extras_only()) on a firmware that writes
    /// lane_data itself (helix::lane_writer). Listed in
    /// private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-ifs-overrides";
    /// Waits before each re-ask of who writes lane_data after a failed query;
    /// once they run out, HelixScreen writes it. A Klipper that is not ready
    /// costs no attempt: the ask waits for notify_klippy_ready.
    static constexpr std::array<uint32_t, 3> kLaneWriterRetryDelaysMs{2000, 5000, 10000};
    /// Waits before each re-read of the IFS objects after it comes back
    /// (refresh_zmod_status_objects()).
    static constexpr std::array<uint32_t, 3> kIfsRefreshRetryDelaysMs{2000, 5000, 10000};
    /// Each ask's own timeout, short beside the default request timeout.
    static constexpr uint32_t kLaneWriterQueryTimeoutMs = 5000;

    /// Whether the firmware writes lane_data, as the last status frame that
    /// said so stated; nullopt before one did. Main thread.
    [[nodiscard]] std::optional<bool> firmware_writes_lane_records() const {
        return firmware_writes_lane_records_;
    }

    /// Ports the firmware drives: kDefaultPorts until a zmod_ifs / zmod_color
    /// frame reports a larger `color_limit`.
    [[nodiscard]] int port_count() const {
        return port_count_.load();
    }
    /// The module's _IFS_CLEAR_EXTRUDER refuses below this nozzle temperature.
    static constexpr int kClearToolheadMinTempC = 150;
    /// Extruder-clear temperature when no lane names a material and the nozzle
    /// has no usable target: ZMOD's own default for the same clear.
    static constexpr int kClearToolheadFallbackTempC = 220;

    /// Which auto-switchover macro package is driving the IFS, if any.
    ///
    /// `None` is stock zMod, whose own `ANALOG_PRUTOK` (zmod_ifs.py) handles
    /// runout-triggered switchover with no plugin required — zmod's user-facing
    /// name is "Infinite Spool Mode". `get_endless_spool_capabilities()`
    /// reports it as `Available`/`FirmwareManaged`/`provider="zmod"`/always-on,
    /// NOT through any AD5X-specific subject. `LessWaste`/`Bambufy` add a
    /// `variable_backup` toggle (default off / on respectively) on top of the
    /// same type+colour+present rule, surfaced as `PluginReadOnly`.
    enum class IfsPlugin : int {
        None = 0,      ///< Stock zMod - no _IFS_VARS macro; ANALOG_PRUTOK runs switchover
        LessWaste = 1, ///< Hrybmo/lessWaste (`less_waste_*` save_variables)
        Bambufy = 2    ///< function3d/bambufy (`bambufy_*` save_variables)
    };

    /// The live switchover state as a tri-state, returned by
    /// backup_state_locked(). Stock zMod is always ON (ANALOG_PRUTOK has no
    /// toggle); the plugin path is the variable_backup value, with UNKNOWN
    /// covering "macro exists but the key was never carried" — and only a
    /// definite OFF justifies telling the user switchover will not happen.
    /// Maps onto helix::printer::EndlessSpoolEnabled in
    /// get_endless_spool_capabilities().
    static constexpr int kBackupUnknown = -1;
    static constexpr int kBackupOff = 0;
    static constexpr int kBackupOn = 1;

    /// Cadence of the Adventurer5M.json freshness poll. Slower while printing:
    /// FFMInfo holds only per-slot colour/type labels, and each poll is a
    /// loopback HTTP GET on a 2-core board that is also feeding the MCU step
    /// queue. PAUSED keeps the fast cadence — a pause is when a user actually
    /// swaps a spool and relabels it.
    static constexpr std::chrono::seconds kJsonPollIdle{5};
    static constexpr std::chrono::seconds kJsonPollPrinting{30};

    /// Should the JSON freshness poll fire now? (public for testing)
    ///
    /// True when the printing->not-printing edge was just crossed — so the
    /// firmware's post-print FFMInfo revert (#965) is seen without waiting out
    /// the slow interval — or when the cadence for the current state elapsed.
    /// While the HelixPrint plugin pushes the file (@p pushing), only the
    /// kVendorPushBackstop interval counts.
    static bool should_poll_json(bool printing_now, bool was_printing,
                                 std::chrono::steady_clock::duration since_last,
                                 bool pushing = false);

    /**
     * @brief Stock AD5X firmware material whitelist.
     *
     * Sending anything outside this list makes the firmware reject the command with
     * "Invalid material type: X. Valid: PLA, PLA-CF, SILK, TPU, ABS, PETG, PETG-CF".
     * get_supported_materials() seeds its result from here and appends user-defined
     * types; the invariant and catalog-selector tests derive their expectations from
     * this array rather than re-typing it, so a change here propagates to its guards.
     */
    static constexpr std::array<const char*, 7> kStockWhitelist{"PLA", "PLA-CF", "SILK",   "TPU",
                                                                "ABS", "PETG",   "PETG-CF"};

    /**
     * @brief Bare filament-sensor names AD5X IFS owns.
     *
     * Native ZMOD post-hub motion sensor ifs_motion_sensor; toolhead
     * head_switch_sensor; lessWaste per-port _ifs_port_sensor_N; older ZMOD
     * _ifs_motion_sensor_N. Static and discovery-free; @p discovery is accepted
     * for signature uniformity. See AmsBackend::sensor_belongs_to_backend (#1054).
     */
    static bool owns_filament_sensor(const std::string& bare_name,
                                     const helix::PrinterDiscovery& discovery);

    /**
     * @brief Klipper objects this backend needs pushed for this printer.
     *
     * Always save_variables (colors, types, tool mapping). Plus `zmod_ifs` and
     * `zmod_color` on firmware that publishes them: ZMOD gained get_status()
     * for both in ghzserg/z_ad5x#12, so the IFS state that every alt-UI used to
     * scrape out of IFS_STATUS / GET_ZCOLOR output is a subscribable object.
     * Klipper's objects/list only carries objects that implement get_status(),
     * which makes their presence in @p discovery the whole capability probe -
     * no version parsing. Below that firmware they are simply absent and the
     * macro/HTTP paths carry on unchanged.
     */
    static std::vector<std::string> required_status_objects(const helix::PrinterDiscovery& hw);

    /**
     * @brief Which of zMod's stock purge-bin macros this printer defines.
     *
     * `_G28` (home only when an axis is unhomed) and `_GOTO_TRASH` (park over
     * the bin) together are the bin route; `PURGE_FILAMENT` is the stock purge.
     * Forge-X and other non-zMod firmware define none of them.
     */
    struct BinPurgeMacros {
        bool home_if_needed = false; ///< gcode_macro _G28
        bool goto_bin = false;       ///< gcode_macro _GOTO_TRASH
        bool stock_purge = false;    ///< gcode_macro PURGE_FILAMENT

        [[nodiscard]] bool bin_route() const {
            return home_if_needed && goto_bin;
        }
    };

    [[nodiscard]] static BinPurgeMacros bin_purge_macros(const helix::PrinterDiscovery& hw);

    /**
     * @brief The gcode run ahead of a user purge: home if needed, then go to the bin.
     *
     * Empty without the bin route. Never homes while @p job_holds_machine: the
     * AD5X's loadcell `_G28` probes down into a paused part.
     */
    [[nodiscard]] static std::string bin_purge_preamble(const BinPurgeMacros& macros,
                                                        bool job_holds_machine);

    /**
     * @brief The runout recovery Purge button's gcode.
     *
     * Over the bin with the stock purge when the printer has both, else a bare
     * extruder move in place. Never homes: a runout is a paused job. The
     * in-place move runs at 10 mm/s, lowered until a @p filament_diameter_mm
     * strand flows no more than @p max_flow_mm3_s (0 = unknown, no change).
     */
    [[nodiscard]] static std::string runout_purge_gcode(const BinPurgeMacros& macros,
                                                        float max_flow_mm3_s = 0.0f,
                                                        float filament_diameter_mm = 1.75f);

    /// What the runout recovery dialog offers, from the state it is built in.
    struct RunoutRecoveryInputs {
        /// The toolhead switch reads filament: Resume can carry on.
        bool head_has_filament = false;
        /// The load the dialog offers (`INSERT_PRUTOK_IFS PRUTOK=n`), or empty
        /// when none is safe: no lane to name, or print_blocks_filament_load().
        std::string load_gcode;
        std::string purge_gcode; ///< runout_purge_gcode()
        std::string unlock_gcode;
        /// The IFS does not answer: nothing that needs it (Load, Recover) is offered.
        bool unit_offline = false;
    };

    /**
     * @brief The runout recovery actions.
     *
     * Head empty: zMod's RESUME refuses while its head switch reads empty, so
     * Load leads when it is offered and Resume never does. Head loaded: Resume
     * leads. Purge and the danger Recover follow in both.
     */
    [[nodiscard]] static std::vector<helix::RecoveryAction>
    runout_recovery_actions(const RunoutRecoveryInputs& in);

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::AD5X_IFS;
    }
    // A LINEAR selector in the strict sense, but a passthrough one: four
    // lines in, a camshaft-driven selector, four lines out - each lane's own
    // tube continues through, unlike ERCF/Tradrack whose selector is itself
    // the convergence onto one output tube.
    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::LINEAR;
    }

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // The convergence the selector does NOT do is delegated to a combiner
        // bolted just above the toolhead: four tubes run the whole way there and
        // the shared path below it is centimetres. The canvas composes the two
        // facts into one drawing.
        t.hub_on_toolhead = true;
        // update_slot_from_state() stamps SlotStatus::LOADED on the seated lane
        // from the firmware's own active-lane pointer plus the head sensor — the
        // same two inputs system_info_.filament_loaded is assigned from — and it
        // re-runs on every path that moves either one, including the
        // FFMInfo.channel adoption in parse_adventurer_json. Reading that stamp
        // therefore never contradicts the aggregate pair, and it survives the #995
        // runout that drops a lane's port sensor while its filament is still at the
        // toolhead (prestonbrown/helixscreen#1199).
        t.has_per_slot_loaded_authority = true;
        // AD5X IFS is the one backend whose filament macros home inside firmware.
        //
        // Both toolhead macros open with `_G28`: `_IFS_REMOVE_CURRENT_PRUTOK` (the
        // unload HelixScreen dispatches for a loaded toolhead) and
        // `_INSERT_PRUTOK_IFS` (behind the `INSERT_PRUTOK_IFS` load), the latter
        // being `_G28` -> heat -> feed -> purge.
        //
        // `_G28` is CONDITIONAL, not an unconditional home. Its whole body is
        // `{% if "xyz" not in printer.toolhead.homed_axes %} _HOME {% endif %}`
        // (ZMOD 1.7.1 `mod/_mod/translate/*/base.cfg`, identical in all 12 language
        // copies). So it homes an unhomed toolhead and no-ops on a homed one, and
        // pairing it with ensure_homed_then() does NOT home twice: our `G28`
        // (itself `_HOME`, via ZMOD's `G28` override in the same base.cfg) leaves
        // `homed_axes` == "xyz", and the macro's `_G28` then falls through
        // (prestonbrown/helixscreen#1248).
        //
        // What this flag is about is the rest of the macro, not the home. The AD5X
        // has a loadcell Z, and the macros drive the toolhead across the bed on
        // their own authority (`_GOTO_TRASH`, `_SBROS_TRASH`, `_CLEAR_REZINA`
        // nozzle wipe) with a `_G28` in front that WILL fire whenever `homed_axes`
        // has been cleared - a Klipper error, an `M84`, a cold resume. Issued while
        // a job owns the toolhead, that motion reaches the part, tripping ZMOD's
        // ZCONTROL_AUTO force trip and shutting Klipper down - recoverable only by
        // a firmware restart. Layer 1
        // (reject_homing_during_active_print) cannot help: the `_G28` is buried in
        // the firmware macro and never crosses our gcode API.
        //
        // So this backend refuses unload/change_tool while PAUSED as well as while
        // PRINTING, and load too unless the toolhead reads homed: a paused load is
        // the only way out of a runout, and on a homed toolhead its `_G28` no-ops
        // (self_home_skipped_when_homed(), print_blocks_filament_load()).
        t.filament_ops_self_home = true;
        // INSERT_PRUTOK_IFS resolves the target lane's configured material temp
        // (get_prutok_config(prutok)['temp']) and _INSERT_PRUTOK_IFS does its own
        // M104 + TEMPERATURE_WAIT, so the UI preheat poll is unnecessary. The
        // backend phase tracker synthesizes the Heat-nozzle step from extruder temp
        // frames, so heat progress still renders in the sidebar.
        t.supports_auto_heat_on_load = true;
        // The toolhead unload, _IFS_REMOVE_CURRENT_PRUTOK, heats, cuts and
        // retracts; the cold per-lane eject needs no heat at all
        // (FILAMENT_BACKEND_AD5X_IFS.md, "Unload routing").
        t.supports_auto_heat_on_unload = true;
        t.supports_force_eject = true;
        // A head no lane claims clears through the extruder-only clear
        // (kClearToolheadSlot), heated cut and retract, after the lane
        // question unload_lane_question() asks.
        t.can_clear_unaccounted_toolhead = true;
        // IFS firmware persists color + material type but NOT spoolman_id,
        // so ToolState must handle spool assignment persistence via Moonraker DB.
        // current_error() raises the unattended-runout detector's fault. It is NOT
        // raised during a job: the detector fires only while PAUSED and only after a
        // 30-180s confirm dwell, so at the sensor edge nothing has fired yet and
        // quieting the toast would open a silent window. Mid-print the toast is the
        // immediate surface.
        t.raises_runout_fault = true;
        // The firmware unloads filament back into the IFS between prints, so the
        // head sensor going empty while the printer is idle is expected, not news.
        t.parks_filament_off_toolhead_when_idle = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    // zMod's INSERT_PRUTOK_IFS opens with `_G28`, which homes only when
    // homed_axes lacks "xyz" (see filament_ops_self_home above), so a paused,
    // homed job may load. The standalone module's IFS_LOAD is unverified and
    // keeps the paused refusal.
    [[nodiscard]] bool self_home_skipped_when_homed() const override {
        return !ifs_module_live_.load();
    }

    // INSERT_PRUTOK_IFS (and the module's IFS_LOAD) first removes whatever the
    // head holds, heating, cutting and retracting it, and skips that only on an
    // empty head sensor. A loaded head therefore makes every load, the seated
    // lane's included, begin with a toolhead unload.
    [[nodiscard]] bool load_unloads_toolhead_now() const override;

    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// The lessWaste tool -> port table, converted to 0-based heads. Ports are
    /// 1-based and 5 is the unmapped sentinel. Falls back to lane-per-tool when
    /// no _IFS_VARS have been seen (native zMod never populates the table).
    [[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override;

    [[nodiscard]] AmsSystemInfo get_system_info() const override;
    /// unit_offline() while zmod_ifs reports the IFS not answering.
    [[nodiscard]] AmsError link_refusal() const override;
    void refresh_translated_texts() override;
    [[nodiscard]] bool is_bypass_active() const override;

    // Unload-action gate (also suppresses Load for the same slot). Keeps the
    // firmware's active slot unloadable even when a runout has cleared the head
    // sensor and dropped the slot's display status below LOADED — that runout is
    // precisely when the user needs Unload (#995). The same flag keeps Load
    // hidden on the active slot, which is intended: don't offer Load on a slot
    // the firmware still considers seated.
    [[nodiscard]] bool can_unload_from_toolhead(int slot_index) const override;

    // Seated-channel-aware: a non-seated lane cold-ejects, so the menu reads
    // "Eject" even when the firmware dropped its active pointer. Mirrors
    // unload_filament()'s eject-vs-toolhead routing (drift-guarded by test).
    [[nodiscard]] bool slot_unloads_to_toolhead(int slot_index, bool loaded_hint) const override;

  protected:
    // Gated by AmsSubscriptionBackend's NVI wrapper. filament_ops_self_home()
    // above is what makes that gate refuse while PAUSED too.
    // select_slot_moves_toolhead() stays false: SET_EXTRUDER_SLOT only points
    // the IFS at a port.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;

  public:
    // ZMOD's INSERT_PRUTOK_IFS self-swaps: _INSERT_PRUTOK_IFS runs
    // IFS_REMOVE_CURRENT_PRUTOK first, which no-ops on an empty head sensor and
    // otherwise heats to the seated lane's configured temp before backing it
    // out (zmod_ifs.py cmd_IFS_REMOVE_CURRENT_PRUTOK). A helix-side
    // unload-before-load is therefore redundant — and the sidebar's swap path
    // would route it to eject_lane(-1) when the head reads empty, silently
    // dropping the load. Load straight through the macro,
    // exactly like the stock screen (zmod_color.py).
    [[nodiscard]] bool needs_unload_before_load(const AmsSystemInfo& info,
                                                int target_slot) const override {
        (void)info;
        (void)target_slot;
        return false;
    }

    // Cold per-lane eject / recover (#996). Issues `IFS_F11 PRUTOK={port}
    // CHECK=0` — a cold retract that drives one idle lane's feed motor backward
    // toward the spool. It does NOT heat the hotend and (CHECK=0) ignores the
    // lane presence/runout sensor, so it recovers a snapped chunk stuck in an
    // idle lane. Refuses the slot currently loaded to the toolhead (use Unload
    // first). Not routed through ensure_homed_then() — no toolhead move.
    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        return true;
    }

    AmsError recover() override;
    AmsError reset() override;

  protected:
    AmsError do_cancel() override;

  public:
    /// Retires the ERROR. On the stock IFS it also releases the operation lock
    /// with IFS_UNLOCK, which moves no filament: an operation that timed out or
    /// failed leaves the IFS locked, and the next load would hang on it. A
    /// module driver fault is left standing: only recover() clears it.
    AmsError clear_fault(int slot_index) override;
    /// reset() retires the ERROR and sends IFS_UNLOCK (IFS_RESET_DRIVER on the
    /// module), which covers everything clear_fault() would send.
    [[nodiscard]] bool reset_retires_fault() const override {
        return true;
    }
    /// Also ends the phase tracking, so a later head-sensor edge cannot drive
    /// the steps of an operation the restart already ended.
    void on_klipper_restarted() override;

    /// False while a firmware-driven filament change runs: its macro holds
    /// the G-code queue, so a cancel would only land after the change ends.
    [[nodiscard]] bool can_cancel_operation() const override;

    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    void set_discovery(const helix::PrinterDiscovery& discovery) override;
    [[nodiscard]] std::string purge_preamble_gcode(bool job_holds_machine) const override;

    /// Pre-print unaccounted gate: the SWITCH pair only, never head_filament_
    /// alone (motion-sensor false negatives, see the block comment above).
    /// nullopt until the switch has ever published a reading.
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;

    /// Asks for the lane in the toolhead when no record names it, offering the
    /// lanes holding filament plus an extruder-only clear; with no lane holding
    /// filament it asks to confirm the clear.
    [[nodiscard]] UnloadLaneQuestion unload_lane_question() const override;

    /// How a toolhead unload finds its lane (#1324).
    enum class UnloadLaneVerdict {
        NotToolhead, ///< head reads empty: the cold lane-eject routing applies
        UnloadLane,  ///< a record names the lane: unload it, no question
        ConfirmLane, ///< one lane holds filament: ask the user to confirm it
        PickLane,    ///< several lanes hold filament: ask which one
        ConfirmClear ///< no lane holds filament: ask to confirm an extruder-only clear
    };

    /// What native ZMOD's unload needs before it names the right lane, given
    /// what Adventurer5M.json last said FFMInfo.channel was.
    enum class NativeLaneDispatch {
        AsRecorded,      ///< the file already records this lane
        Declare,         ///< the file records 0: declare the lane first
        RecordUnread,    ///< the file has not been read: nothing is known
        NoRecord,        ///< the file was read and has no FFMInfo.channel
        RecordNamesOther ///< the file records a different lane
    };

    /// Pure: @p lane is 0-based, @p file_read says Adventurer5M.json has been
    /// read, @p file_channel is FFMInfo.channel as read from it (1-based,
    /// 0 = none), nullopt when the file carries no such record.
    [[nodiscard]] static NativeLaneDispatch native_lane_dispatch(int lane, bool file_read,
                                                                 std::optional<int> file_channel);

    struct UnloadLaneInputs {
        /// Standalone IFS module; false is native ZMOD.
        bool module = false;
        /// 0-based lane a record names (active slot, seated channel, ZMOD's
        /// FFMInfo.channel, the remembered lane), -1 for none.
        int recorded_lane = -1;
        /// The module's `ifs_at_hub` record, 0-based, -1 for none. Ignored on
        /// native ZMOD, which keeps no such record.
        int at_hub_lane = -1;
        /// Per-lane filament presence at the IFS entry.
        std::array<bool, kMaxPorts> present{};
        /// The toolhead sensor reads filament.
        bool head_loaded = false;
    };

    struct UnloadLaneDecision {
        UnloadLaneVerdict verdict = UnloadLaneVerdict::NotToolhead;
        /// The lane for UnloadLane and ConfirmLane, else -1.
        int lane = -1;
    };

    /// Pure: which lane a toolhead unload takes, and whether to ask the user.
    [[nodiscard]] static UnloadLaneDecision decide_unload_lane(const UnloadLaneInputs& in);

    /// Which auto-switchover plugin the live printer has, from the same two
    /// signals apply_user_edit()/apply_save_variables_locked() already trust: the
    /// detected variable prefix and the `gcode_macro _ifs_vars` existence latch.
    /// Returns IfsPlugin::None whenever has_ifs_vars_ is false - stale
    /// `less_waste_*` rows left behind by an uninstalled plugin must not read as
    /// "installed", which is exactly what the latch exists to prevent.
    [[nodiscard]] IfsPlugin get_plugin() const;

    /// The plugin's `variable_backup` setting, or nullopt when there is no
    /// plugin (stock zMod) or the macro's get_status() dict never carried the
    /// key (a version that does not declare it). Distinct from
    /// backup_state_locked(): stock zMod returns nullopt here but backup_state
    /// reports ON, because ANALOG_PRUTOK is always-on regardless of any plugin.
    /// nullopt means UNKNOWN for the plugin path and must never be reported as
    /// "off" - see kBackupUnknown.
    [[nodiscard]] std::optional<bool> plugin_backup_enabled() const;

    /// True while the backend is holding an unattended-runout fault (see
    /// evaluate_runout_locked). Distinct from `action == ERROR`, which the
    /// operation-timeout backstop also produces.
    [[nodiscard]] bool runout_active() const;

    // Endless spool
    //
    // The cross-backend view of what get_plugin() / plugin_backup_enabled()
    // already know, and the ONLY path this state takes to the UI. There are no
    // AD5X-specific subjects: AmsState publishes `ams_endless_state` /
    // `ams_endless_text` from these capabilities for every backend, and a
    // per-firmware subject could only ever describe one printer's answer.

    /**
     * @brief IFS auto-switchover as a shared capability.
     *
     * Three modes, all `Available` — switchover exists in stock zMod too:
     *   - stock zMod (`!has_ifs_vars_`): `ANALOG_PRUTOK` runs unconditionally
     *     on head runout. `FirmwareManaged` / `provider="zmod"` / always-on.
     *   - bambufy: `variable_backup` (default on) gates `_RUNOUT_HEAD`.
     *     `PluginReadOnly` / `provider="bambufy"`.
     *   - lessWaste: `variable_backup` (default off) gates `_RUNOUT_HEAD`.
     *     `PluginReadOnly` / `provider="lessWaste"`.
     * `enabled` mirrors `variable_backup` including its genuine Unknown on the
     * two plugin paths; stock zMod has no toggle, so it reports a definite On.
     *
     * Deliberately **read-only** rather than editable: `backup` is never written
     * today, and `write_ifs_var()` rides the same `_IFS_VARS` unknown-command
     * latch that has already been seen to drop out from under us mid-session -
     * an editable toggle would silently stop working with no way to tell.
     *
     * get_endless_spool_config() is deliberately NOT overridden either: the
     * firmware computes the match at runout time (find_backup_slot_locked) and
     * stores no per-slot relation, so the base's empty relation is the honest
     * answer. endless_spool_backup_eligibility() is where the rule is exposed.
     *
     * @note Takes `mutex_`; callers must NOT hold it.
     */
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /**
     * @brief The AD5X switchover rule, not the generic material-compatibility one.
     *
     * Exact material AND exact colour AND the port reporting filament present -
     * the same three conditions find_backup_slot_locked() applies, sharing one
     * implementation so the advertised rule and the enforced rule cannot drift.
     *
     * @note Takes `mutex_`; callers must NOT hold it.
     */
    [[nodiscard]] helix::printer::BackupEligibility
    endless_spool_backup_eligibility(int slot_index, int backup_slot) const override;

  protected:
    /// The recovery buttons for whichever fault is currently latched.
    ///
    /// Two shapes: the operation-timeout fault keeps the lone "Recover"
    /// (IFS_UNLOCK), and an unattended runout gets runout_recovery_actions().
    /// Caller holds mutex_ (the base declares that contract; mutex_ is
    /// non-recursive, so this must not lock).
    [[nodiscard]] std::vector<helix::RecoveryAction> build_recovery_actions() const override;

  public:
    // Backend-driven step model for the right-side vertical operation tracker.
    // The AD5X synthesizes 3 firmware phases (HEATING→CUTTING→UNLOADING /
    // HEATING→LOADING→PURGING) from extruder temp + head sensor in
    // apply_phase_action_locked(); these expose them as labelled steps + the
    // current-step subject so the tracker advances instead of falling back to
    // the legacy coarse AmsAction model.
    [[nodiscard]] OperationStepModel get_operation_step_model(StepOperationType op) const override;
    [[nodiscard]] lv_subject_t* get_operation_step_index_subject(StepOperationType op) override;

    // User-initiated state refresh. Re-reads Adventurer5M.json (the JSON poll
    // is the primary truth source on both old and new zmod) and schedules a
    // GET_ZCOLOR SILENT=1 follow-up to refresh the active-slot view. Both
    // calls are debounced/coalesced internally so this is safe to invoke
    // from screen-activation hooks.
    void request_resync() override;

    /// Colour and type go to the firmware (IFS_SET_MATERIAL on the module,
    /// else Adventurer5M.json plus the plugin's _IFS_VARS); everything else
    /// goes in the lane_data record, which takes colour and type only from the
    /// firmware's echo.
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    // Restore the module's identity tool map (T<n> -> lane n+1). The wire
    // table is the only mapping state, so resetting is one verb — no local
    // table to unwind.
    AmsError reset_tool_mappings() override;

    // Answers from the tool_map_ register whichever adapter filled it: the
    // Forge-X module's printer.ifs.tool_map echo, or the ZMOD plugin's
    // save_variables table. set_tool_mapping() dispatches the same way —
    // IFS_MAP_TOOL for the module, the _IFS_VARS tools= write for the plugin,
    // with the wire table taking precedence when both signals exist. With
    // neither there is no table to read and no verb to reach, which is what
    // remap_ready() below reports, so the print-start path does not silently
    // drop a user-supplied remap.
    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// On stock Z-Mod (zmod_direct_feed_applies_locked()) bypass is the
    /// firmware's direct feed: enable saves the user's three settings, then
    /// writes the direct-feed values; disable writes the saved ones back.
    AmsError enable_bypass() override;
    AmsError disable_bypass() override;

    // Match the AFC/Happy Hare pattern: HelixScreen must NOT auto-call
    // server.spoolman.post_spool_id for AD5X. AD5X has no per-spool identity
    // (no RFID/color sensing) so the lane->spool link can be stale after a
    // physical swap; auto-firing set_active_spool against a stale link bumped
    // "last used" on the wrong spool (#1071). AD5X has no native
    // active-spool mechanism either, so this simply disables auto active-spool
    // tracking for this printer. All Spoolman writes become explicit-user-only.
    [[nodiscard]] bool manages_active_spool() const override {
        return true;
    }

    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::Native;
    }

    // Both gated on the SAME question: did one of the two firmware stacks
    // that can carry a remap identify itself? Either the Forge-X [ifs] module
    // publishing its live tool_map, or ZMOD with the lessWaste/bambufy
    // plugin's _IFS_VARS macro (has_ifs_vars_). Native is what this backend
    // is BUILT to do; with neither signal, set_tool_mapping() can only mutate
    // local state the firmware ignores, and get_tool_mapping() returns
    // nothing to build a topology from. Defined out-of-line because both
    // latches live under mutex_.
    //
    // remap_ready() also holds where the print start carries the map itself
    // (print_start_params()): the pick lands in that print with no table to
    // write, so it readies a remap without making a table to own.
    [[nodiscard]] bool remap_ready() const override;
    [[nodiscard]] bool owns_tool_mapping_table() const override;

    /// Each slot as its 1-based IFS port, where the print start takes the map
    /// (helix::print_start).
    [[nodiscard]] helix::PrintStartParams
    print_start_params(const std::map<int, int>& tool_slots) const override;

    // IFS retracts filament from the extruder at end-of-print by default, so
    // the toolhead is expected to be empty at the next print-start. Suppresses
    // the pre-print runout warning modal.
    [[nodiscard]] bool auto_unloads_after_print() const override {
        return true;
    }

    // AD5X IFS firmware (ZMOD) validates material against a fixed whitelist
    // and rejects anything outside it with "Invalid material type: X. Valid: ...".
    // The UI dropdown is filtered to this list and outgoing values are normalized
    // via normalize_material() before being sent to firmware.
    [[nodiscard]] std::optional<std::vector<std::string>> get_supported_materials() const override;

    // Firmware-specific aliases for the shared normalize_material() pipeline.
    // AD5X treats SILK as distinct from PLA, but the shared filament DB
    // groups silk variants under compat_group "PLA" (most printers don't
    // make that distinction), so without these aliases "Silk PLA" would
    // collapse to "PLA" instead of "SILK".
    [[nodiscard]] std::vector<std::pair<std::string, std::string>>
    get_material_aliases() const override;

    using ZColorSlot = helix::ad5x::ZColorSlot;
    using ZColorSilentResult = helix::ad5x::ZColorSilentResult;

  protected:
    void on_started() override;
    void on_stopping() override;
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS AD5X-IFS]";
    }

    SlotInfo* cached_slot_locked(int slot_index) override;
    SlotInfo* identity_slot_locked(int slot_index) override;
    [[nodiscard]] const SlotInfo* slot_info_locked(int slot_index) const override {
        const auto* entry = slots_.get(slot_index);
        return entry ? &entry->info : nullptr;
    }

    /// IFS firmware states colour, material, presence and the tool map, and
    /// nothing else on the resolver-owned identity: brand, spool name, colour
    /// name, the catalog pick and the Spoolman vendor id come from the lane's
    /// records alone. Those are cleared before every paint (the port's
    /// SlotInfo persists across frames), so a dropped record stops showing
    /// rather than living on in the struct - except a field the port's
    /// override record carries, which takes that record's value: an edit's
    /// identity must survive the frames between the edit and the server
    /// refiling the spool's record.
    ///
    /// The binding id (spoolman_id, spoolman_filament_id) is deliberately
    /// NOT cleared: a record going away is not an unlink, and
    /// slot_still_bound_to() keys off spoolman_id to route the server's next
    /// answer onto the port it belongs to, so the binding must survive the
    /// gap for a refile to repaint the same spool.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;

  private:
    friend class Ad5xIfsTestAccess;
    friend class Ad5xPerSlotLoadedHelper;

    /// Applies the `save_variables` rows. Caller must hold mutex_.
    void apply_save_variables_locked(const helix::ad5x::SaveVariables& parsed);
    /// Fold a `printer.ifs` tool_map into the tool map. The table's presence is
    /// the remap capability gate as well. Returns true when something we publish
    /// changed. Caller must hold mutex_.
    bool apply_ifs_tool_map_locked(const helix::ad5x::ToolMap& parsed);
    /// Re-derive each lane's SlotInfo::mapped_tool from tool_map_ — the one
    /// place the reverse direction is projected onto the slot model the UI
    /// reads. Shared by both adapters' edges and set_tool_mapping(). Caller
    /// must hold mutex_.
    void rebuild_slot_tool_mapping_locked();
    /// Install the 1:1 table T0..T3 -> lanes 1..4 and unmap every higher tool,
    /// then project it onto the slot model. This is what the standalone [ifs]
    /// module's own macros route with, and the fallback when two plugin
    /// prefixes disagree. Caller must hold mutex_.
    void install_identity_tool_map_locked();
    /// Withdraw the lessWaste/bambufy contract and hand the tool map back to
    /// whatever still owns it. The plugin's `_tools` rows stay in
    /// save_variables after the macro goes away, so tool_map_ keeps routing
    /// through them unless it is re-derived here; the module latch is one-shot
    /// and cannot do it a second time. Caller must hold mutex_.
    void demote_ifs_vars_locked();
    /// Apply the "the plugin's `_ifs_vars` macro is gone" verdict: latch it
    /// missing, drop the contract, and forget the settings the macro carried.
    /// A FIRMWARE_RESTART can unload the plugin under a running session, so
    /// this is reachable long after startup decided otherwise. Caller must
    /// hold mutex_.
    void apply_ifs_vars_macro_absent_locked();
    void parse_port_sensor(int port_1based, bool detected);
    void parse_head_sensor(bool detected);
    // Belt-and-suspenders head-loaded derivation from GET_ZCOLOR's "Extruder:"
    // summary, for native Z-Mod where the head switch sensor may not stream
    // under the stock filament_*_sensor sections (#1065). Asserts loaded
    // on "Extruder: N" and clears on "Extruder: None" ONLY when physical presence
    // corroborates an empty head — never strands seated filament on a firmware
    // that drops the extruder pointer post-runout (#995) nor clobbers a real
    // head switch sensor whose lane still reads present. Returns true if
    // head_filament_ changed. Caller MUST hold mutex_.
    bool derive_head_loaded_from_summary_locked(const ZColorSilentResult& result);
    // A COMMANDED unload that reached its terminal state empties the toolhead, so
    // clear head-loaded directly. Unlike a passive "Extruder: None" (runout/print-
    // end, #995), a tracked unload is unambiguous and must NOT wait on the lane-
    // presence corroboration in derive_head_loaded_from_summary_locked(): filament
    // often parks in the lane after an unload, leaving the silk sensor present, so
    // that path would leave the slot stuck LOADED. Caller MUST hold mutex_.
    void clear_head_loaded_after_unload_locked();
    /// Is the toolhead empty, for the purpose of choosing between the heated
    /// toolhead unload and a cold per-lane eject?
    ///
    /// Single source of truth for three sites that MUST agree —
    /// do_unload_filament()'s router, its context-menu mirror
    /// slot_unloads_to_toolhead(), and eject_lane()'s seated-lane refusal. If
    /// they disagreed, "Unload" could route to eject_lane() only for eject_lane()
    /// to refuse it with "Unload from toolhead first."
    ///
    /// The SWITCH pair is the authority when it has ever reported, never the
    /// conflated head_filament_: parse_head_sensor() writes head_filament_ from
    /// BOTH the switch AND ifs_motion_sensor, and the motion sensor is
    /// device-confirmed to read filament_detected=false on a lane that is loaded
    /// but idle (class-header NOTE). Claiming "empty" off that false negative
    /// sends seated, un-cut filament to a cold eject, which grinds it
    /// (#981). The opposite error - claiming loaded when empty -
    /// only wastes a firmware no-op, so the predicate is deliberately biased
    /// toward "loaded."
    ///
    /// On motion-only firmware head_switch_seen_ stays false and this falls back
    /// to !head_filament_, the motion-only reading.
    ///
    /// PROXY, not the firmware's own gate. cmd_IFS_REMOVE_CURRENT_PRUTOK
    /// early-returns on get_extruder_sensor() (zmod_ifs.py:1149), which reads an
    /// ADC - `temperature_sensor filamentValue`, result = value >= 0.72 when
    /// value > 0.3, and True otherwise, i.e. a missing reading counts as loaded
    /// (zmod_ifs.py:353-361). HelixScreen does not subscribe to `filamentValue`
    /// anywhere. Subscribing to it is the proper fix and would make this
    /// predicate exact; it needs a real AD5X to confirm the object is actually
    /// published, and we have neither hardware nor an `ad5x` mock profile.
    /// Caller MUST hold mutex_.
    [[nodiscard]] bool head_empty_for_unload_routing_locked() const;

    /// The 0-based lane a slotless toolhead unload acts on when neither the live
    /// pointer nor the seated channel names one: the remembered seated lane, if
    /// that lane still holds filament.
    [[nodiscard]] std::optional<int> remembered_unload_lane_locked() const;

    /// decide_unload_lane() over the live state. Caller MUST hold mutex_.
    [[nodiscard]] UnloadLaneDecision unload_lane_decision_locked() const;

    /// The gcode that cuts and clears the extruder and retracts no lane, for
    /// filament no lane can be named for.
    [[nodiscard]] static std::string clear_toolhead_gcode(bool module_live, int nozzle_target_deci);

    /// Temperature for an extruder clear no lane's material can name: the
    /// nozzle's own target when the clear accepts it, else the fallback.
    [[nodiscard]] static int clear_toolhead_temp_c(int nozzle_target_deci);

    /// Why only the extruder clear can run when native ZMOD's file has no lane record.
    [[nodiscard]] static std::string no_lane_record_message();
    // One-shot fetch of /mod_data/user.cfg. Parses the [zmod_ifs] section for
    // `filament_<NAME>: <TEMP>` entries — zmod's mechanism for user-defined
    // material types beyond the AD5X firmware whitelist (e.g., PLA+, RPLA,
    // HELIX). 404 → no-op (not a zmod printer or no user.cfg present).
    void fetch_user_cfg_materials();
    // One-shot fetch of /mod_data/filament.json — zmod's per-filament-type
    // table holding the unload tube length (filament_tube_length) and feed
    // speed (filament_ifs_speed) that eject_lane() needs for a real, full lane
    // retract. Mirrors read_adventurer_json's download_file + tok.defer
    // threading discipline. 404 → flip filament_json_supported_ false for the
    // session (not a zmod printer). filament.json changes rarely so this is a
    // one-shot fetch at startup/reconnect, NOT a periodic poll.
    void fetch_filament_json();
    // Populates filament_eject_params_ + filament_eject_default_ from a
    // filament.json body. Malformed JSON logs and leaves the cache untouched.
    void parse_filament_json(const std::string& content);
    void update_slot_from_state(int slot_index);

    /// Put @p info on port @p slot_index's caches and on @p slot, the half an
    /// edit and a sync share, and return the firmware-valid material spelling
    /// written. Colors and materials stay untouched here: they are
    /// firmware-truth caches only a printer frame (a parse) moves, and a write
    /// through them would repaint the Firmware record with the caller's own
    /// values before any gcode has left the process. Caller holds mutex_.
    std::string write_port_locked(int slot_index, SlotInfo& slot, const SlotInfo& info);

    /// Rebuild @p slot_index's status and paint, then lay @p color_rgb and
    /// @p material back over the identity update_slot_from_state() took from
    /// the firmware caches: the write that led here is on neither the caches
    /// nor the lane yet (an edit's declaration is filed by
    /// commit_user_edit() once apply_user_edit() returns; a sync files
    /// nothing). Caller holds mutex_.
    void settle_port_locked(int slot_index);
    // Layer any configured FilamentSlotOverride for `slot_index` over `slot`,
    // mutating `slot` in place. Override wins for every non-default field;
    // default values (empty string, 0, -1.0 weights) fall through to the parsed
    // firmware data untouched. Called from update_slot_from_state so every
    // parse path (save_variables, Adventurer5M.json, GET_ZCOLOR SILENT=1) picks
    // up the override before the SlotInfo is exposed via events.
    // External-edit sync: if the firmware-reported color for `slot_index`
    // differs from the previously observed value, treat it as an external
    // color/material edit (Mainsail console, AD5X LCD, native zmod dialog,
    // CHANGE_ZCOLOR from any non-Helix path) and refresh the stored override
    // so Moonraker DB lane_data stays in sync with zmod truth. This is what
    // OrcaSlicer's MoonrakerPrinterAgent reads. The sync ONLY writes to
    // Moonraker DB via override_store_->save_async — it does NOT issue
    // CHANGE_ZCOLOR or write Adventurer5M.json, so it cannot trigger zmod's
    // material-confirmation popup.
    //
    // Sync policy (NOT clear — color change alone is NOT a physical-swap
    // signal, and treating it as one wipes lane_data every time the user
    // retitles a color via the printer LCD):
    //   - Existing override: update color_rgb + material in place, fire save_async.
    //     brand/spool_name/spoolman_*/weights/color_name are PRESERVED.
    //   - No existing override: create a minimal one carrying just color +
    //     material (so lane_data has a record for Orca even when the user has
    //     never edited the slot via Helix), fire save_async.
    //   - Slot is empty (no filament — placeholder #808080 read from JSON):
    //     update baseline only, no sync. Eject is handled separately by
    //     parse_adventurer_json calling clear_override_locked directly.
    //
    // Called from update_slot_from_state BEFORE apply_resolved_lane, so the
    // check sees firmware-truth (not the resolved value). First observation
    // on a given slot is a baseline and never fires a sync.
    //
    // `observed_color = nullopt` is the explicit "no color reading" signal —
    // empty colors_[idx] (parse hasn't filled yet, transient JSON race). It
    // is ignored: never updates the baseline, never fires a sync. Pure black
    // (#000000 = 0x000000) is a legitimate user color and MUST be passed as
    // `std::optional<uint32_t>{0}`, not nullopt — the previous "0 = no signal"
    // sentinel silently dropped genuine black filament from external-edit
    // detection.
    //
    // Returns true if a sync was actually triggered (color delta detected,
    // slot has filament). Caller uses this to decide whether to push the
    // updated colors_/materials_ snapshot through _IFS_VARS so the
    // lessWaste/bambufy plugin's private save_variables track zmod truth.
    bool check_external_color_change(int slot_index, std::optional<uint32_t> observed_color,
                                     bool slot_has_filament);
    // Material counterpart to check_external_color_change. A firmware TYPE
    // change that leaves the color unchanged (user picks a new material on the
    // zmod COLOR menu / LCD, or an external CHANGE_ZCOLOR ... TYPE=) never
    // trips the color detector, so the record's material would go stale beside
    // the firmware's (prestonbrown/helixscreen#981/#1065). Same contract as the
    // color detector: first observation is a baseline, empty material is the
    // "no reading" signal (ignored), and on a real delta it fires
    // sync_override_to_firmware_locked(). Returns true if a sync fired.
    bool check_external_type_change(int slot_index, const std::string& observed_material,
                                    std::optional<uint32_t> observed_color, bool slot_has_filament);
    // Drop the temperatures a person set for the slot once @p observed_material,
    // the type the firmware states, is another material's than theirs.
    void drop_outgoing_temps_locked(int slot_index, const std::string& observed_material);
    // The temperatures a person set, laid on the slot: no firmware frame
    // carries them. Only where they are those of the material the slot shows.
    void paint_record_temps_locked(int slot_index, SlotInfo& slot,
                                   const helix::ams::FilamentSlotOverride& ovr) const;
    // Copy the firmware's colour and type into the slot's lane_data record
    // (mirror_firmware_identity_locked()) and count the sync for the _IFS_VARS
    // push. Caller must hold mutex_. True when the record changed.
    bool sync_override_to_firmware_locked(int slot_index, uint32_t firmware_color,
                                          const std::string& firmware_material);
    // Copy the firmware changes owed since before the first record read.
    void on_lane_records_read_locked() override;
    // On a private store, the fields the firmware holds stay out of it.
    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) override;
    // What the private store keeps of the fields the firmware may hold.
    [[nodiscard]] static helix::ams::ExtrasFields private_extras_fields();
    // On a firmware that writes lane_data, read lane_data once for the notes
    // HelixScreen kept there (carry_over_lane_extras_locked()).
    void refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) override;
    // Take @p status's answer to who writes lane_data (helix::lane_writer):
    // the first answer opens the lane record store, and a changed one opens it
    // again on the other namespace. A frame that says nothing changes nothing.
    // Main thread, without mutex_.
    void apply_lane_writer_status(const nlohmann::json& status);
    // Ask the objects that answer who writes lane_data (attempt is 1-based).
    // A reply without the answer, or a failure once kLaneWriterRetryDelaysMs
    // has run out, opens lane_data. Main thread.
    void query_lane_writer(int attempt);
    // query_lane_writer(@p attempt) after @p delay_ms, for this session only.
    void schedule_lane_writer_query(int attempt, uint32_t delay_ms);
    // Re-ask once Klipper is ready, when an ask found it was not.
    void register_lane_writer_ready_listener();
    static constexpr const char* kLaneWriterReadyHandler = "ifs_lane_writer_ready_watcher";
    // Copy HelixScreen's own lane_data extras into an empty private store, once,
    // when both reads are in. Caller holds mutex_.
    void carry_over_lane_extras_locked();
    // Open the store on lane_data, or on kOverrideNamespace when the firmware
    // writes lane_data. Main thread, without mutex_.
    void open_ifs_lane_records(bool firmware_writes);
    // File the read of lane_data: the extras of the records HelixScreen wrote
    // there, for the carry-over. Main thread.
    void adopt_own_lane_extras(const nlohmann::json& namespace_doc);
    // File @p status's per-slot identity (helix::lane_writer::slot_identities).
    // Returns whether a slot's reading changed on a firmware that writes
    // lane_data, so the frame repaints every slot. Caller holds mutex_.
    bool apply_firmware_identities_locked(const nlohmann::json& status);
    // The firmware edit command's identity parameters for the slot's staged
    // record, on a firmware that writes lane_data; empty elsewhere. A
    // temperature goes out only when it differs from @p prior, the slot's
    // record before the edit. Caller holds mutex_.
    [[nodiscard]] std::string
    firmware_identity_params_locked(int slot_index, const std::string& material,
                                    const helix::ams::FilamentSlotOverride& prior) const;
    void parse_adventurer_json(const std::string& content);
    void read_adventurer_json();
    void register_zcolor_listener();
    // Listener body — extracted so tests can drive it directly without a live
    // MoonrakerClient. Returns true if the line was buffered as part of an
    // in-flight GET_ZCOLOR response (i.e., it was NOT treated as an external
    // change trigger). Buffering-and-suppressing our own response avoids the
    // self-feedback spam loop that hit v0.99.51 (zmod's GET_ZCOLOR macro body
    // echoes RUN_ZCOLOR/CHANGE_ZCOLOR tokens which would otherwise re-arm
    // schedule_zcolor_query() at ~2-4 Hz).
    bool on_gcode_response_line(const std::string& line);
    // Apply a zmod COLOR-menu per-slot row as firmware truth. The root "Select
    // print materials" dialog renders one row per slot carrying that slot's
    // CURRENT color/material:
    //   // action:prompt_button 1: SILK|RUN_ZCOLOR SLOT=1 HEX=F330F9 TYPE=SILK|primary|F330F9
    // zmod re-renders it after every edit, so the row lands ~100ms after the
    // user's tap — well ahead of the debounced GET_ZCOLOR, which can race the
    // firmware write and return the pre-edit value (#1065:
    // a type change can stay stale on screen for 40s). Returns true if a row was
    // recognised and applied. Caller must NOT hold mutex_.
    bool apply_color_menu_slot_row(const std::string& line);
    void register_klippy_ready_listener();
    // Re-query `gcode_macro _ifs_vars` and update the latch + has_ifs_vars_.
    // Fired from notify_klippy_ready so a FIRMWARE_RESTART that adds or
    // removes the lessWaste/bambufy plugin macro doesn't leave us caching
    // the wrong has_ifs_vars_ for the rest of the helixscreen session.
    void recheck_ifs_vars_macro();
    void unregister_moonraker_listeners();
    void schedule_json_reread();
    // True when `content` differs from the last observed Adventurer5M.json
    // body. Updates last_json_content_ on change. Single source of truth for
    // the "did the JSON change?" decision used by both the initial read and
    // the periodic poll.
    bool note_json_content(const std::string& content);
    // Lightweight HTTP poll that downloads Adventurer5M.json and only fires
    // schedule_zcolor_query() when content actually changed, in place of an
    // unconditional timed GET_ZCOLOR: the JSON download is invisible
    // to the gcode console, so polling here costs nothing user-visible while
    // still catching native-dialog edits zmod makes outside our gcode path.
    void poll_adventurer_json();
    // What a poll does with a body it downloaded, and what a pushed body gets:
    // when it differs from the last one seen, parse it and schedule the
    // GET_ZCOLOR / IFS_STATUS follow-up tagged @p reason. True when it
    // differed. Main thread.
    bool apply_json_content(const std::string& content, const char* reason);
    // Adventurer5M.json pushed by the HelixPrint plugin. Main thread.
    void on_vendor_state(const nlohmann::json& payload);
    // Fold the plugin's current answer into vendor_push_, reading the file
    // once when that owes a read. Main thread.
    void refresh_vendor_push();
    /// Apply a status frame's zmod_ifs / zmod_color objects through the normal
    /// apply path. Call with mutex_ RELEASED - apply_zcolor_result() locks.
    /// @return true if the frame carried either object.
    bool apply_zmod_status_objects(const nlohmann::json& status);

    /// Record zmod_ifs `available`. Going false makes the IFS read offline: its
    /// unit reports disconnected, lane presence reads unknown and every gated
    /// op is refused (link_refusal()). Coming back re-reads the IFS
    /// objects, since a diff frame does not resend a reading that did not
    /// change. Logs each transition once. Call with mutex_ RELEASED.
    void note_ifs_available(bool available);
    /// Query zmod_ifs / zmod_color whole and apply the answer. An answer that
    /// fails, or carries no port reading, is asked again after
    /// kIfsRefreshRetryDelaysMs; past the last, the lanes stay unknown until a
    /// frame carrying Ports arrives.
    void refresh_zmod_status_objects(int attempt = 1);
    void retry_zmod_status_refresh(int attempt, const std::string& why);
    /// The IFS answers and its lanes have a port reading taken since it last
    /// went down. False means presence is unknown and lane actions are refused.
    [[nodiscard]] bool ifs_answering() const {
        return ifs_available_.load() && !ifs_ports_stale_.load();
    }
    /// The toolhead holds filament by either reading: head_filament_, or the
    /// head switch pair, which stays true on a loaded lane the motion sensor
    /// reads idle. Caller holds mutex_.
    [[nodiscard]] bool head_reads_loaded_locked() const {
        return head_filament_ || (head_switch_seen_ && head_switch_present_);
    }
    /// @p detail, plus the link refusal while the IFS does not answer.
    [[nodiscard]] std::string with_link_note(std::string detail) const;

    /// Apply a status frame's `ifs` / `ifs_materials` objects (the standalone
    /// IFS module) through the normal apply path, then refine system_info_
    /// .action from the board's `activity`. Call with mutex_ RELEASED - it
    /// locks internally.
    /// @return true if the frame carried either object.
    bool apply_ifs_module_objects(const nlohmann::json& status);

    /// Z-Mod's change macro keeps the target tool in
    /// `gcode_macro END_CHANGE_FILAMENT`.last_data.channel from the start of a
    /// filament change to its end, and 99 otherwise. Its runout auto-swap and
    /// its own tool changes run through it without any op of ours, so while it
    /// reads a tool the backend reports SELECTING and a head-sensor edge in
    /// that window counts as a change, not a runout. Call with mutex_
    /// RELEASED - it locks internally.
    void apply_zmod_change_macro(const nlohmann::json& status);

    // GET_ZCOLOR SILENT=1 primary-truth query. zmod's Adventurer5M.json
    // is a stale last-known-colors cache; SILENT=1 emits one line per
    // physically loaded slot (filtered by live per-port sensors) plus a
    // summary line. See project_ifs_data_sources.md for rationale.
    void query_zcolor_silent();
    void schedule_zcolor_query(const char* reason = "unknown");
    void finalize_zcolor_response();
    void apply_zcolor_result(const ZColorSilentResult& result);

    std::string build_color_list_value() const;
    std::string build_type_list_value() const;
    /// Shared shape logic for the `_IFS_VARS colors=` / `types=` payloads.
    /// The two plugins index these arrays differently: bambufy keeps 4-entry
    /// PORT-indexed lists, while lessWaste keeps kToolMapSize-entry
    /// TOOL-indexed lists projected through tool_map_ (`variable_tools` — its
    /// `_RUNOUT_HEAD` backup scan iterates tool slots, not ports, and a
    /// port-indexed 4-entry payload truncates the arrays wholesale, #1247).
    /// `colors` selects which per-port array supplies each entry. An edit's
    /// push splices its own values over @p override_slot (the arrays still
    /// hold the printer's last reading); every other call site reads the
    /// arrays as firmware truth. @p override_slot < 0 reads arrays only.
    /// An empty @p override_value is a value (a cleared material), so the
    /// slot index alone discriminates.
    std::string build_ifs_list_value(bool colors, int override_slot = -1,
                                     const std::string& override_value = {}) const;
    /// The `_IFS_VARS tools=` payload: the ZMOD plugin contract's whole-table
    /// write (the macro replaces the array, not individual entries).
    std::string build_tool_map_value() const;
    /// Push a correctly-shaped `colors=`/`types=` pair into `_IFS_VARS` after
    /// apply_save_variables_locked() observed a truncated lessWaste array (the
    /// persisted damage from the #1247 bug — SAVE_VARIABLE keeps it across
    /// reboots). Called from handle_status() with mutex_ released
    /// because execute_gcode() blocks.
    void dispatch_ifs_vars_repair();
    AmsError write_ifs_var(const std::string& key, const std::string& value);
    /// Persist @p hex (bare, no '#') and @p material to the slot's FFMInfo
    /// entry. The values are the caller's — an edit's own, not the
    /// firmware-truth caches, which still hold the printer's last reading
    /// until the echo parse moves them.
    AmsError write_adventurer_json(int slot_index, const std::string& hex,
                                   const std::string& material);
    // Direct filesystem write to the resolved AD5X-stock-ZMOD config path. Used
    // when helix-screen runs on the same host as Moonraker AND the canonical
    // config path is present + writable; bypasses Moonraker's HTTP upload (which
    // does an os.rename across mount points on AD5X stock-ZMOD and corrupts the
    // file via EXDEV on the symlinked /usr/prog/config target). Returns
    // command_failed if the path isn't set or the read-modify-write fails.
    AmsError write_adventurer_json_local(int slot_index, const std::string& hex,
                                         const std::string& material);
    // Resolve the on-disk Adventurer5M.json path when running on the same host
    // as Moonraker. Sets local_adventurer_json_path_ to the realpath of the
    // file if it exists and is regular; otherwise leaves it empty so we fall
    // back to the Moonraker upload path.
    void detect_local_adventurer_json_path();
    void detect_load_unload_completion(bool head_detected);

    // Unattended runout detection (#1250)
    //
    // The hole this fills: detect_load_unload_completion() only reacts to a head
    // transition while action is LOADING or UNLOADING, and check_action_timeout()
    // only runs while an operation phase is active. A head drop at IDLE with no
    // phase tracking therefore produced nothing at all - the print sat paused with
    // an empty toolhead and HelixScreen said nothing.
    //
    // The authority is the SWITCH pair (head_switch_seen_ && !head_switch_present_),
    // never head_filament_: the motion sensor also writes head_filament_ and reads
    // false on a loaded-but-idle lane, so gating on it would fire on healthy idle.

    /// Record a toolhead SWITCH reading and maintain the runout edge state.
    /// Arms head_empty_since_ only on a genuine present->absent transition, and
    /// clears both the stamp and any latched runout when filament returns.
    /// Caller must hold mutex_.
    void note_head_switch_reading_locked(bool detected);

    /// Stamp "a filament-moving command was just dispatched". Any head-empty
    /// window that opens within kRunoutOpSuppression of the stamp belongs to
    /// that operation, not to a runout. Covers the paths that leave the backend
    /// IDLE and armless: eject_lane() and the three early returns in
    /// do_unload_filament() that route to it. Caller must hold mutex_.
    void note_filament_op_dispatch_locked();

    /// Evaluate the runout predicate and latch/clear the fault. Returns true when
    /// it changed observable state (so the caller emits EVENT_STATE_CHANGED).
    /// Caller must hold mutex_.
    bool evaluate_runout_locked();

    /// Drop the latched runout back to IDLE. Caller must hold mutex_.
    void clear_runout_locked(const char* why);
    /// ERROR -> IDLE with the runout latch, phase tracking and detail cleared.
    void retire_fault_locked(const char* why);
    /// recover() and reset(): retire the fault and the runout, then unlock the
    /// IFS driver. Takes mutex_.
    AmsError retire_fault_and_unlock(const char* why);
    /// The module's last activity was driver_error. Guarded by mutex_.
    bool module_driver_fault_ = false;

    /// Compose the user-facing runout text, including the plugin sentence that
    /// answers "will the printer switch to a backup spool by itself?".
    /// Caller must hold mutex_.
    [[nodiscard]] std::string build_runout_detail_locked() const;

    /// Strict backup-spool match for @p runout_slot: a port qualifies only when
    /// its filament TYPE and COLOUR both equal the ran-out lane's and its own
    /// port sensor reads filament present. Returns a 0-based slot index, or -1
    /// when nothing qualifies. Deliberately strict - this is what the hint text
    /// promises, and promising more than the plugin delivers is the #1247
    /// misexpectation. Caller must hold mutex_.
    [[nodiscard]] int find_backup_slot_locked(int runout_slot) const;

    /// The single-pair form of find_backup_slot_locked()'s rule: could
    /// @p candidate stand in for @p slot? Both that scan and the public
    /// endless_spool_backup_eligibility() run through here, so what the UI would
    /// offer and what the firmware would pick cannot diverge. Caller holds mutex_.
    [[nodiscard]] bool backup_eligible_locked(int slot, int candidate) const;

    /// How long the toolhead must read authoritatively empty, while paused and
    /// idle, before the fault is raised. Longer when a plugin with backup
    /// switching is installed: that plugin's own recovery pauses, unloads and
    /// loads a replacement lane, which takes minutes and must not be
    /// interrupted by us declaring a runout on top of it. Caller holds mutex_.
    [[nodiscard]] std::chrono::seconds runout_confirm_delay_locked() const;

    /// Apply the `variable_*` payload of a `gcode_macro _ifs_vars` get_status()
    /// dict. Returns true when something we publish changed. Caller must hold
    /// mutex_.
    bool apply_ifs_vars_macro_locked(const helix::ad5x::IfsVarsMacro& macro);

    /// The `variable_backup` tri-state (BACKUP_*). Feeds both the runout warning
    /// log and get_endless_spool_capabilities()' `enabled` axis, so the number in
    /// the log and the sentence on screen cannot disagree. Caller holds mutex_.
    [[nodiscard]] int backup_state_locked() const;

    // Between the moment WE start a load/unload (load_filament / unload_filament)
    // and the moment the operation finalizes (head transition completes, or the
    // action-timeout backstop fires), this tracker synthesizes the firmware's
    // internal phases from primary signals (extruder temp/target + head sensor)
    // and a secondary, corroborating parse of RESPOND lines. It overwrites
    // system_info_.action so the UI's existing step mapping advances correctly,
    // and sets a dynamic system_info_.operation_detail string.
    //
    // Sequences:
    //   Unload: HEATING → (temp ≥ target) CUTTING → (head drop) UNLOADING → IDLE
    //   Load:   HEATING → (temp ≥ target) LOADING → (head rise)  PURGING   → IDLE
    //
    // active gates the tracking: when INACTIVE (external or firmware-initiated
    // action changes), detect_load_unload_completion snaps to IDLE on a head
    // transition.
    struct IfsPhaseTracker {
        bool active = false; // true between begin and finalize
        bool is_unload = false;
        bool reached_target_once = false; // current temp ever within ~0.5°C of target
        bool seen_head_drop = false;      // head sensor true→false (cut/retract started)
        bool seen_head_rise = false;      // head sensor false→true (filament reached nozzle)
        int target_deci = 0;              // heat target in deci-degrees (×10), 0 = unknown
        // Set when load_filament() dispatches while another lane is currently
        // seated (seated_chan_ != target). INSERT_PRUTOK_IFS then runs an
        // IMPLICIT UNLOAD of the seated lane before the actual load, which
        // easily runs past the 90s LOADING budget (loading ch2 with ch4
        // seated takes ~2min in total). The flag
        // extends LOADING to kSwapLoadingTimeoutSeconds in check_action_timeout.
        // Cleared by end_phase_tracking_locked on op completion.
        bool swap_expected = false;
        int swap_port = 0; // the lane a swap ends on, 1-based; 0 = not a swap
    };
    IfsPhaseTracker phase_tracker_;
    int last_extruder_temp_deci_ = 0; // deci-degrees (×10)
    // Rebuilds operation_detail in the current language while it is composed
    // from translated parts; empty when the detail is a key or firmware text.
    std::function<std::string()> detail_composer_;
    int last_extruder_target_deci_ = 0; // deci-degrees (×10)

    // Capture op-start state + set active. Caller must hold mutex_.
    void begin_phase_tracking_locked(bool is_unload);
    void set_phase_heat_target_locked(int target_deci, int temp_deci);
    // Reset tracker (clears active). Caller must hold mutex_.
    void end_phase_tracking_locked();
    // Drive the phase machine on an extruder temp/target frame. Caller holds mutex_.
    void on_extruder_temp_locked(int temp_deci, int target_deci);
    // Drive the phase machine on a head-sensor transition. Caller holds mutex_.
    void on_head_transition_locked(bool detected);
    // Recompute system_info_.action + operation_detail + operation_phase from
    // tracker state. Caller must hold mutex_. Returns true when
    // system_info_.action actually changed — the caller releases mutex_ and
    // then emits EVENT_STATE_CHANGED (the lock contract requires emit_event with
    // the lock NOT held; see ams_subscription_backend.h). NOT emitting here is
    // what left the busy state unpublished until the next ~1.4s status frame.
    bool apply_phase_action_locked();
    // Set system_info_.operation_detail to a catalog key or firmware text, shown
    // through lv_tr(). Caller must hold mutex_.
    void set_operation_detail_locked(std::string detail);
    // Set operation_detail from @p compose, text built from translated parts, and
    // keep it so refresh_translated_texts() rebuilds it in a new language.
    // Caller must hold mutex_.
    void set_composed_detail_locked(std::function<std::string()> compose);
    // Finalize a phased load/unload to IDLE when its zmod macro completes (the
    // gcode ack). The reliable terminal signal for the synthesized Retract /
    // Purge phases, which have no sensor event of their own — without it the op
    // sticks until the 90s timeout flips to ERROR (raza616 stuck-on-Retract /
    // stuck-on-Purging). @p is_unload selects which op this ack belongs to. Takes
    // mutex_ internally; no-op if the op already finalized or a different op is
    // now in flight.
    void finalize_op_after_macro(bool is_unload);
    // The failure half of finalize_op_after_macro(): the zmod macro errored
    // (e.g. "Filament 2 stalled in IFS"), so the op will never finish and goes
    // to ERROR now with the firmware's message, instead of holding the panel
    // busy until the action timeout. An RPC timeout is not a failure - the macro
    // may still be running - so it leaves the op to the timeout, unless
    // @p may_still_run is false: the macro was never sent. Same ownership rule
    // and locking as finalize_op_after_macro().
    void fail_op_after_macro(bool is_unload, const MoonrakerError& err, bool may_still_run = true);
    // Home if needed, then send a load macro that finalizes or fails the op on
    // its own answer.
    AmsError dispatch_load_macro(std::string gcode);

    int find_first_tool_for_port(int port_1based) const;

    // Map active_tool_ -> system_info_.current_slot via tool_map_. Single source
    // of truth shared by handle_status and apply_zcolor_result so the
    // seated slot updates immediately when IFS_STATUS reports a new Chan instead
    // of waiting for the next status frame. Caller must hold mutex_.
    void recompute_current_slot_locked();

    // Persist the remembered seated lane to the Moonraker "lane_data" DB so it
    // survives a power cycle (the firmware forgets Chan across a reboot, #1065).
    // slot0 >= 0 writes the lane index; slot0 < 0 clears the key. Fire-and-forget
    // (no-op when there is no override_store_, e.g. in unit tests). Caller holds
    // mutex_; the store call dispatches asynchronously and does not block.
    void persist_seated_slot_locked(int slot0);

    // While module_owns_seated_lane_locked(), make the remembered seated lane
    // mirror module_loaded_ (cleared when it names no lane), so the
    // remembered lane can never name a different lane than the module's own
    // record (prestonbrown/helixscreen#1897). Caller holds mutex_.
    void sync_remembered_lane_to_module_locked();

    // The module is live, no lessWaste/bambufy plugin owns the tool map, and
    // `ifs_loaded` has been published: module_loaded_ is the seated lane.
    // Caller holds mutex_.
    bool module_owns_seated_lane_locked() const;

    // Belt-and-suspenders for #1065: the firmware does NOT blank
    // FFMInfo.channel / IFS_STATUS Chan when a lane is ejected (same stickiness as
    // ffmColor/ffmType), so a stale seated pointer at the just-ejected lane would
    // keep offering Unload until the next head-gated poll. If the seated channel
    // or FFMInfo.channel points at the ejected lane, zero both and recompute so
    // the affordance dies immediately. Returns true if it changed state. The lane
    // can't be the genuinely-seated one — eject_lane() refuses that when the head
    // is loaded. Caller holds mutex_.
    bool clear_seated_if_ejected_locked(int slot_index);

    // Debug trace of the seated-authority state (#1065): dumps
    // ffm_channel_ / seated_chan_ / current_slot / head_filament_ / switch
    // authority / port presence so a debug bundle can confirm whether
    // FFMInfo.channel stays stale through an eject->poll and whether the head-gate
    // fired. Debug level, off the hot path. Caller holds mutex_.
    void log_seated_state_locked(const char* where) const;

  private:
    /// @p zmod_change_ending: the status frame being handled ends the Z-Mod
    /// change itself, so Klipper reading idle in it is that change finishing.
    void check_action_timeout(bool zmod_change_ending = false);
    // Reset the indeterminate ("Working…") no-progress clock. Called on every
    // genuine load/unload progress signal. Caller must hold mutex_.
    void note_phase_progress_locked();

    // Cached state from save_variables
    // Variable prefix: "less_waste" (lessWaste/zmod) or "bambufy" — auto-detected from
    // whichever save_variables are present on the printer.
    std::string var_prefix_ = "less_waste";
    std::array<std::string, kMaxPorts> colors_;    // Hex strings: "FF0000"
    std::array<std::string, kMaxPorts> materials_; // Material names: "PLA"

    // Per-filament-type eject parameters parsed from /mod_data/filament.json:
    // material name -> {filament_tube_length (LEN), filament_ifs_speed (SPEED)}.
    // Consumed by eject_lane() to drive a full per-material lane retract via
    // IFS_F11 LEN=.. SPEED=.. instead of the firmware default. Guarded by
    // mutex_. filament_eject_default_ holds the file's "default" entry (or the
    // hardcoded {1000, 1200} when absent) used when a lane's material is empty
    // or not present in the table.
    std::map<std::string, std::pair<int, int>> filament_eject_params_;
    std::pair<int, int> filament_eject_default_{1000, 1200};
    // filament.json availability latch (mirrors json_poll_supported_): starts
    // true, flips false permanently on a 404 so non-zmod printers stop fetching.
    std::atomic<bool> filament_json_supported_{true};
    // User-defined material types extending the firmware whitelist. Two
    // sources, both surfaced via get_supported_materials():
    //   - bambufy_custom_types in save_variables (when bambufy is/was active);
    //     apply_save_variables_locked() populates this regardless of has_ifs_vars_
    //     because user-defined types are orthogonal to plugin activation.
    //   - [zmod_ifs] filament_<NAME>: <TEMP> in /mod_data/user.cfg (zmod's
    //     own mechanism); fetched once via fetch_user_cfg_materials() at
    //     backend start.
    // Guarded by its own mutex (NOT mutex_) so get_supported_materials() —
    // called from normalize_material() inside write_port_locked(), which
    // holds mutex_ — doesn't deadlock. Both writers (apply_save_variables_locked
    // and fetch_user_cfg_materials) currently take mutex_ AND
    // custom_types_mutex_; lock order is mutex_ → custom_types_mutex_.
    mutable std::mutex custom_types_mutex_;
    std::vector<std::string> custom_material_types_;
    std::array<int, kToolMapSize> tool_map_;    // tool_map_[tool] = port, kUnmappedPort for none
    std::array<bool, kMaxPorts> port_presence_; // Per-port filament sensor state
    // Ports in use, 1..port_count_. Atomic so the const print-start and routing
    // reads need no lock; written under mutex_ by apply_port_count_locked().
    std::atomic<int> port_count_{kDefaultPorts};
    // Regroup the slot registry for @p count ports (clamped). True when the
    // count changed. Caller holds mutex_.
    bool apply_port_count_locked(int count);
    // The lane number a 1-based port is valid for: 1..port_count().
    [[nodiscard]] bool valid_port(int port) const {
        return port >= 1 && port <= port_count_.load();
    }
    [[nodiscard]] bool valid_slot(int slot_index) const {
        return slot_index >= 0 && slot_index < port_count_.load();
    }
    // Whether any presence signal has ever spoken for each port. The first
    // sighting is the session's baseline, never an insert edge, so the insert
    // notice never fires for a spool that was already seated at boot.
    // Guarded by mutex_.
    std::array<bool, kMaxPorts> presence_observed_{};

    // Presence-edge bookkeeping shared by every presence source (per-port
    // sensors, IFS_STATUS Ports, GET_ZCOLOR slot lines, the pre-SILENT JSON
    // inference): ends the port's echo suppression on any transition and
    // raises the unverified-insert notice on a rising edge a presence sensor
    // observed. A file-inferred edge (sensor_edge false) never raises the
    // notice: Adventurer5M.json latches identity across an eject and our own
    // edit writes it, so its rising edge is as likely to be the write coming
    // back as a spool going in. Caller must hold mutex_.
    void note_presence_transition_locked(int slot_index, bool was_present, bool now_present,
                                         bool sensor_edge = true);
    // An ejected lane reads empty at once, but its port reads occupied until the
    // retract clears it, 25 to 100 s later, or until the user pulls the filament
    // out. The hold keeps those readings from passing for a fresh spool. It ends
    // at the port's first empty reading, or at the first occupied one after the
    // eject finished, which means the filament never left. Guarded by mutex_.
    enum class EjectHold : uint8_t { None, Running, Finished };
    std::array<EjectHold, kMaxPorts> eject_hold_{};
    // The silk sensor lags the end of the retract by about a second.
    static constexpr uint32_t kEjectSettleMs = 1500;
    // True when an occupied reading of @p idx is its eject still running. An
    // empty reading releases the hold. Caller holds mutex_.
    bool eject_holds_reading_locked(size_t idx, bool detected);
    // The eject's last command was answered: judge the port once it has settled.
    void on_eject_finished(int slot_index);
    void judge_ejected_port(int slot_index);
    int active_tool_ = -1; // -1 = none
    // Physically seated port from IFS_STATUS "Chan" (1-based; 0 = none). Persists at
    // the seated port while loaded-idle (when GET_ZCOLOR's "Extruder:" reads
    // None), so it is the seated-channel authority for unload routing. Stored
    // unconditionally — independent of has_ifs_vars_ / tool_map_ — because the
    // tool_map_-derived current_slot can disagree with it on the plugin path.
    int seated_chan_ = 0;
    // Firmware's own record of the seated toolhead lane, parsed from
    // Adventurer5M.json "FFMInfo.channel" (1-based; 0 = none/absent). This is the
    // field the firmware's _IFS_REMOVE_CURRENT_PRUTOK unload macro resolves the
    // seated channel from, and it stays put while idle — unlike IFS_STATUS "Chan",
    // which tracks the last lane the switching mechanism touched, including a
    // zmod COLOR-menu slot SELECTION that moves no filament (#1065: editing
    // lane 3 makes Chan=3 while FFMInfo.channel stays 2). When
    // >0 it is the seated authority, overriding a divergent Chan in
    // apply_zcolor_result. 0 (nothing seated, or forgotten across a reboot) falls
    // back to the persisted-lane floor / Chan.
    int ffm_channel_ = 0;
    // Adventurer5M.json has been read at least once.
    bool ffm_file_read_ = false;
    // FFMInfo.channel exactly as Adventurer5M.json last said it, nullopt before
    // the first read or when the file has no integer channel. ffm_channel_ is
    // Helix's working copy and is zeroed locally on an eject while the file
    // keeps the ejected lane.
    std::optional<int> ffm_file_channel_;
    // Last lane (0-based slot index) we saw loaded to the toolhead, persisted to
    // the Moonraker "lane_data" DB (sibling "seated" key) so it survives a power
    // cycle. The firmware forgets the seated channel across a reboot — IFS_STATUS
    // "Chan" comes back 0 even with a lane physically at the head
    // (#1065). On cold boot, when head_filament_ is true but Chan==0 and
    // this lane's port still reads present, it is restored as the seated channel
    // so the Unload/Eject menu labels correctly. nullopt = nothing remembered.
    std::optional<int> persisted_seated_slot_;
    // The standalone module's `ifs_at_hub` save_variable (1-based; 0 = none):
    // the lane holding the shared path, claimed before any feed enters it, so
    // it survives a load that failed after the feed. Read only while the
    // module is live; native ZMOD writes no such row.
    int module_at_hub_ = 0;
    // The standalone module's `ifs_loaded` save_variable (1-based, clamped to
    // a real lane; 0 = none), nullopt while save_variables carries no such
    // row. Stored before the module latch for the same reason as
    // module_at_hub_. When module_owns_seated_lane_locked() it is the seated
    // authority and the remembered lane is never consulted: the module keeps
    // this record across restarts itself.
    std::optional<int> module_loaded_;
    // Gates the cold-boot seated-lane restore to genuine power-cycle amnesia.
    // False until we observe a definitive seated signal this session — a real
    // IFS_STATUS Chan>0, or a confirmed-empty head (Chan==0 with head_filament_
    // false). While false, a Chan==0 reported with the head still loaded is the
    // post-reboot "firmware forgot which lane" case and the remembered lane is
    // restored. Once true, a Chan==0 is a genuine "nothing seated" and clears the
    // loaded slot (#1065).
    bool seated_resolved_since_boot_ = false;
    // Latches true the first time IFS_STATUS "Ports" is observed. Once the
    // RS-485 silk-sensor presence truth is available, (1) the legacy
    // Adventurer5M.json ffmColor presence inference must NEVER run — that
    // inference resurrects an emptied channel from its persisted colour when
    // GET_ZCOLOR SILENT gets (even falsely) demoted; and (2) we keep firing
    // IFS_STATUS even after a SILENT demotion so Ports presence stays live
    // (query_zcolor_silent / schedule_zcolor_query) (#981).
    // Atomic: written under mutex_ in apply_zcolor_result, read unlocked in the
    // schedule/query gates.
    std::atomic<bool> ifs_status_ports_seen_{false};
    bool external_mode_ = false;
    /// Stock Z-Mod's direct-feed settings from the latest save_variables frame.
    std::optional<zmod_direct_feed::Settings> zmod_feed_;
    /// SAVE_ZMOD_DATA is defined. Set once by set_discovery() before start().
    bool has_zmod_settings_macro_ = false;
    /// The lessWaste/bambufy _IFS_VARS macro is defined, rows or not: the
    /// plugin owns bypass. Set once by set_discovery() before start().
    bool has_ifs_vars_macro_ = false;
    /// The bypass state a write just asked the firmware for, reported until a
    /// frame shows it, the write fails, or a frame after the write's answer
    /// shows otherwise.
    std::optional<bool> bypass_pending_;
    /// The pending write has been answered.
    bool bypass_write_answered_ = false;
    /// What the firmware's own state says bypass is.
    [[nodiscard]] bool firmware_bypass_locked() const;
    /// The firmware has a bypass mode enable_bypass() switches: stock Z-Mod's
    /// direct feed, once its settings frame is read, or the plugin's `external`.
    /// False on the Forge-X module and before either is seen, where bypass is a
    /// local flag only.
    [[nodiscard]] bool firmware_switches_bypass_locked() const;
    /// Settle bypass_pending_ against a frame just applied.
    void settle_bypass_pending_locked();
    /// Send @p gcode as the write switching bypass to @p target;
    /// @p on_answered runs on main once the firmware has taken it.
    AmsError send_bypass_write(const std::string& gcode, bool target,
                               std::function<void()> on_answered = nullptr);
    /// Where the user's settings wait while direct feed is on. Main thread.
    std::unique_ptr<zmod_direct_feed::SavedSettingsStore> direct_feed_store_ =
        std::make_unique<zmod_direct_feed::ConfigSavedSettingsStore>();
    /// Bypass is stock Z-Mod's direct feed: the settings macro, and neither
    /// the plugin's _IFS_VARS nor the standalone module owns the mode.
    [[nodiscard]] bool zmod_direct_feed_applies_locked() const;
    bool head_filament_ = false;
    // Toolhead SWITCH-sensor authority, tracked separately from the conflated
    // head_filament_. parse_head_sensor() writes head_filament_ from BOTH the
    // switch AND the ifs_motion_sensor, and the motion sensor is device-confirmed
    // to read filament_detected=false while a lane is loaded-but-idle (header NOTE
    // above). So head_filament_==false is NOT trustworthy on its own. The
    // FFMInfo.channel / IFS_STATUS Chan head-gate (#1065) must only reject a
    // sticky seated channel when an AUTHORITATIVE empty-head reading exists — i.e.
    // the switch sensor itself says empty — never on a motion-only false-negative.
    // head_switch_seen_ latches true once the filament_switch_sensor /
    // zmod_ifs_switch_sensor head_switch_sensor namespace reports; head_switch_present_
    // holds the switch's last reading. The gate authority is
    // (head_switch_seen_ && !head_switch_present_). When no switch is published
    // (motion-only firmware), head_switch_seen_ stays false and the gate never
    // fires, so the seated lane is preserved.
    bool head_switch_seen_ = false;
    bool head_switch_present_ = false;

    // Unattended runout detection (#1250)
    // Set on a genuine head-switch present->absent EDGE; nullopt otherwise. An
    // edge, not a level, on purpose: a printer that boots already paused with an
    // empty toolhead has no runout to report, and a level test would invent one.
    std::optional<std::chrono::steady_clock::time_point> head_empty_since_;
    // Instant of the last filament-moving dispatch (load / unload / change tool /
    // eject). Default-constructed = the epoch, so a fresh backend is never
    // suppressed. See note_filament_op_dispatch_locked().
    std::chrono::steady_clock::time_point last_filament_op_dispatch_{};
    // True while system_info_.action == ERROR *because of* a runout rather than
    // an operation timeout. current_error() and build_recovery_actions() branch
    // on it; recover()/reset()/cancel() clear it alongside the ERROR itself.
    bool runout_active_ = false;
    // 0-based lane that was seated when the toolhead emptied (-1 = unknown). The
    // firmware routinely drops its active pointer on a runout, so this is
    // captured at raise time from whichever authority still had it.
    int runout_slot_ = -1;
    // Head must read authoritatively empty this long, paused and idle, before the
    // fault is raised. Long enough to ride out a status-frame hiccup and to give
    // a firmware-driven sequence a chance to put filament back, short enough that
    // the user is not left staring at a stopped print with no explanation.
    static constexpr std::chrono::seconds kRunoutConfirmDelay{30};
    // The lessWaste backup switchover is itself an unload + load, minutes long,
    // during which the toolhead is legitimately empty on a paused print. Wait it
    // out before claiming the runout is unattended.
    static constexpr std::chrono::seconds kRunoutConfirmDelayWithBackup{180};
    // A head-empty window opening within this long after a filament-moving
    // dispatch is attributed to that operation. Covers eject_lane() and
    // do_unload_filament()'s early returns, which leave action IDLE.
    static constexpr std::chrono::seconds kRunoutOpSuppression{30};

    helix::printer::SlotRegistry slots_;

    // Native ZMOD IFS has no per-port sensors — infer port presence from active
    // tool + head sensor state so the UI doesn't show all slots as EMPTY.
    bool has_per_port_sensors_ = false;

    // True if _IFS_VARS macro is available (lessWaste or bambufy plugin).
    // False for native ZMOD, which stores color/type in Adventurer5M.json
    // (read/written via Moonraker HTTP file API).
    bool has_ifs_vars_ = false;

    // True once a printer.ifs status frame carried the tool_map key — the
    // Forge-X [ifs] module's live slicer-tool -> lane table. That field is
    // one of the two remap signals (the other is has_ifs_vars_) and, when
    // live, the writer of tool_map_ and the path set_tool_mapping() takes:
    // it emits IFS_MAP_TOOL and the echo frame promotes the mapping. The
    // module publishes tool_map from construction, so a module that is
    // present but predates the field never arms this. Guarded by mutex_.
    bool ifs_tool_map_live_ = false;

    // Latch: starts TRUE (pessimistic) — cleared when a `gcode_macro
    // _ifs_vars` query returns a non-empty variables dict (real macro
    // present). Prevents the race where a notify_status_update with
    // save_variables arrives between subscription registration and the
    // initial query callback, which would set has_ifs_vars_ = true before
    // we've verified the macro is loaded. Re-evaluated on every
    // notify_klippy_ready via recheck_ifs_vars_macro() so a FIRMWARE_RESTART
    // that adds/removes the macro takes effect without restarting
    // helixscreen — also forces has_ifs_vars_ = false when the macro goes
    // missing after a restart, and on Unknown-command responses to our own
    // _IFS_VARS writes (self-heal). Note: Klipper/Kalico return `{}` for
    // missing objects rather than erroring the query, so empty-vs-non-empty
    // is the discriminator, not key presence.
    bool ifs_macro_confirmed_missing_ = true;

    // `variable_backup` from the `gcode_macro _ifs_vars` get_status() dict:
    // lessWaste's "auto-switch to a matching backup spool on runout" toggle
    // (docs/devel/printers/FLASHFORGE_AD5X_SUPPORT.md § lessWaste-Specific
    // Variables; a real dump in printer-research/FLASHFORGE_AD5X_IFS_ANALYSIS.md
    // shows `variable_backup: 0`, i.e. the feature exists but ships OFF).
    // nullopt = the dict never carried the key, which is NOT the same as off and
    // must be reported as unknown. Never observed on a device by us - the value
    // is read and displayed, nothing branches on it except the wording and the
    // longer runout confirm delay.
    std::optional<bool> ifs_backup_variable_;

    // `variable_ifs_unlock_after_boot` from the same dict: lessWaste's own
    // post-boot `IFS_F18` workaround for the IFS lane clamps sticking after a
    // power cycle (the "stock screen glitch" its README names). Log-only
    // visibility — the plugin runs its `_UNLOCK_IFS` delayed gcode itself when
    // this is on, and HelixScreen must not send hardware motion unprompted.
    // Recorded because a plain reboot may itself change IFS behavior; a debug
    // bundle should answer whether the plugin's unlock was armed (#1247).
    std::optional<bool> ifs_unlock_after_boot_;

    // Set by apply_save_variables_locked() when a lessWaste `<prefix>_colors` or
    // `_types` save_variables array arrives with fewer than kToolMapSize
    // entries — the truncation signature of the #1247 mirror bug. Consumed
    // (read + cleared) by handle_status() under the same lock hold,
    // then dispatched after unlock. Guarded by mutex_.
    bool ifs_vars_repair_staged_ = false;

    std::atomic<bool> reread_pending_{false};

    // Main-thread-only: counts CHANGE_ZCOLOR trigger lines seen in the gcode
    // stream since the last coalesced re-read fired. zmod re-emits CHANGE_ZCOLOR
    // on every edit, so a single user action produces a burst of trigger lines
    // (24 within 3s in one field log). Rather than log one line each, the
    // counts are folded into a single consolidated line when reread_apply runs.
    // Both the increments (on_gcode_response_line) and the read/reset
    // (reread_apply) run on the main thread via the UpdateQueue, so no atomic is
    // needed.
    //
    // The two are counted apart because they mean opposite things. An edit is
    // somebody changing a colour; a menu render is zmod echoing the buttons of a
    // dialog whose options nobody has picked yet. Reporting a menu render as a
    // detected change describes a printer doing something it is not doing, and
    // a bundle is often the only account of what happened.
    int external_change_burst_count_ = 0;
    int menu_render_burst_count_ = 0;

    // Signature (count + per-slot color/material) of the slots parsed from the
    // last Adventurer5M.json read. Native ZMOD re-reads the file on every sensor
    // change / ~5s poll cycle; comparing against this lets the "Loaded N slots"
    // line log at INFO only when the parsed set actually changed.
    std::string last_parsed_signature_;

    // GET_ZCOLOR SILENT=1 query state.
    // zcolor_silent_supported_ starts optimistic; a prompt-style response
    // flips it false for the session (not retried).
    std::atomic<bool> zcolor_query_active_{false};
    std::atomic<bool> zcolor_query_pending_{false};
    // Coalesce-gate for schedule_zcolor_query(): true while a debounce worker is
    // in flight. zmod re-emits the "Select print materials" prompt on every
    // CHANGE_ZCOLOR, so a single color edit produces a burst of trigger lines —
    // without this gate each one would submit its own fast()-pool worker (20+ in
    // a 40ms window), every one holding a pool slot through its 500ms sleep
    // while only a single query ever fires. zcolor_query_pending_
    // carries the "refresh wanted" signal, so later callers just set it and
    // return. Mirrors reread_pending_ on schedule_json_reread().
    std::atomic<bool> zcolor_schedule_armed_{false};
    std::atomic<bool> zcolor_silent_supported_{true};
    // Latches true the first time GET_ZCOLOR SILENT=1 returns genuine silent
    // content (a summary or slot line — NOT just the IFS_STATUS JSON). Once
    // confirmed, a later prompt dialog is the user's own interactive zmod colour
    // menu colliding with our in-flight query, NOT our query degrading, so it does
    // not demote zcolor_silent_supported_ (#981).
    std::atomic<bool> zcolor_silent_confirmed_{false};
    std::mutex zcolor_buffer_mutex_;
    std::vector<std::string> zcolor_response_buffer_;
    // Diagnostic counter — incremented on every schedule_zcolor_query() call.
    // Exposed via Ad5xIfsTestAccess so the listener-feedback test
    // can assert that buffered response lines never re-arm a query.
    std::atomic<uint32_t> zcolor_schedule_count_{0};
    // Diagnostic counter — incremented only when a debounce worker is actually
    // submitted (past the zcolor_schedule_armed_ gate). Lets the coalescing test
    // assert that a burst of triggers spawns a single worker, not one each.
    std::atomic<uint32_t> zcolor_worker_submit_count_{0};
    // Diagnostic-only: which operation triggered the next/current GET_ZCOLOR +
    // IFS_STATUS query, threaded into the IFS_STATUS Chan log line for field
    // diagnostics. const char* to string literals (no allocation). _pending_ is
    // set by schedule_zcolor_query(reason); _active_ is promoted from it when
    // query_zcolor_silent() actually fires. Main-thread only; not synchronized.
    const char* zcolor_query_reason_pending_ = "unknown";
    const char* zcolor_query_reason_active_ = "unknown";

    // JSON poll state: download Adventurer5M.json on a slow tick and compare
    // to last-seen content. Hash-by-equality is fine here — file is a few
    // hundred bytes and changes are rare. json_poll_supported_ flips false
    // permanently on a 404 so non-zmod printers stop trying.
    std::atomic<bool> json_poll_in_flight_{false};
    std::atomic<bool> json_poll_supported_{true};
    std::string last_json_content_; // protected by mutex_
    // The HelixPrint plugin pushes Adventurer5M.json while its feature is
    // ready; the periodic poll stands down for as long as it does.
    helix::VendorStateTracker vendor_push_;
    static constexpr const char* kVendorPushFeature = "vendor_ad5x";
    static constexpr const char* kVendorPushVendor = "ad5x";
    static constexpr int kVendorPushMinVersion = 1;

    // Action timeout tracking. action_start_time_ is reset on every phase
    // transition (apply_phase_action_locked) so each phase gets its own window.
    // HEATING needs a longer budget: a real AD5X cold-start unload heats
    // ~26°C→230°C in ~158s (longer for high-temp materials approaching 300°C),
    // which far exceeds the 90s general timeout. 300s is a UI backstop only —
    // Klipper's own verify_heater aborts a genuinely stuck heater within ~1-2
    // min and the macro errors out, so this never gates real functionality.
    static constexpr int kActionTimeoutSeconds = 90;
    static constexpr int kHeatingTimeoutSeconds = 300;
    // A real purge runs far longer than the generic 90 s phase window (raza616:
    // ~3 min whole-op from cold; Vger1700 hit the 90 s ERROR twice mid-purge,
    // #1065). PURGING gets its own budget AND its clock is reset on
    // ifs_motion_sensor activity (see handle_status), so the budget is
    // effectively "time since filament last moved" — a long-but-healthy purge is
    // never falsely failed, a genuinely stalled one still surfaces ERROR.
    static constexpr int kPurgingTimeoutSeconds = 240;
    // INSERT_PRUTOK_IFS with another lane currently seated runs an implicit
    // UNLOAD first (heat → cut → retract, ~50-90s) before the actual load
    // begins. The 90s LOADING budget would fire mid-swap
    // (loading ch2 while ch4 is seated raises a "Loading error, feeding filament
    // to nozzle (timed out)" popup even though the op completes). 180s covers the full
    // swap with margin; the head-drop reset in on_head_transition_locked is
    // the primary defence, this is the belt-and-suspenders backstop for
    // firmware variants where the head sensor doesn't transition reliably.
    static constexpr int kSwapLoadingTimeoutSeconds = 180;
    std::chrono::steady_clock::time_point action_start_time_;

    // Indeterminate ("Working…") detector (#1065). Distinct from the
    // coarse ERROR budgets above: those flip a stalled op to ERROR after minutes,
    // this flips a SHORT ~8s no-progress window into a busy indicator so the
    // frozen live-temp number ("Heat 225/230") doesn't read as a hang while the
    // shared main-thread status feed is starved on the constrained box.
    // last_phase_progress_time_ is reset on every genuine progress signal
    // (temp-VALUE change, head transition, motion, phase change, op start);
    // when it goes stale past the threshold check_action_timeout raises
    // system_info_.operation_indeterminate. last_progress_temp_deci_ gates the
    // temp reset on a value change (not every frame) so a frozen subject — which
    // stops changing value — lets the clock elapse. Both under mutex_.
    static constexpr int kIndeterminateThresholdSeconds = 8;
    std::chrono::steady_clock::time_point last_phase_progress_time_;
    int last_progress_temp_deci_ = 0; // deci-degrees of the last progress-noting temp frame

    // Rate-limit gate for the JSON-content poll. handle_status kicks
    // poll_adventurer_json() if at least kJsonPollInterval has elapsed since
    // the last kick.
    // Default-constructed time_point is the epoch, so the first status update
    // after backend start fires a poll immediately.
    std::chrono::steady_clock::time_point last_json_poll_kick_{};

    // RAW_PRINT_STATE_OK: names the wire state this member caches.
    // Was the printer in PrintJobState::PRINTING at the previous status update?
    // Used to spot the printing->done edge and force an off-cadence poll there,
    // so the slower in-print interval never delays seeing the firmware's
    // post-print FFMInfo revert (#965).
    bool json_poll_was_printing_ = false;
    /// Set once a status frame carries zmod_ifs or zmod_color. From then on the
    /// firmware pushes what poll_adventurer_json() and the periodic GET_ZCOLOR
    /// went looking for, so both stand down: no loopback HTTP GET every 5s on a
    /// 2-core board, no gcode round trip that queues behind a stalled IFS op.
    std::atomic<bool> zmod_status_live_{false};
    /// zmod_ifs `available`, true until a frame says otherwise: firmware that
    /// does not publish the field keeps the IFS answering. While false, Ports
    /// and Chan are the reading from before the link dropped, and are ignored.
    std::atomic<bool> ifs_available_{true};
    /// Set when the IFS goes down, cleared when a port reading lands after it
    /// is back: until then port_presence_ is the pre-outage reading.
    std::atomic<bool> ifs_ports_stale_{false};
    /// Last `Chan` a zmod_ifs frame actually carried. Moonraker publishes
    /// diffs, so a frame that moved only a silk sensor omits Chan entirely -
    /// and every presence update in apply_zcolor_result() lives inside its
    /// Chan block. Omitted means unchanged, so the reader re-supplies this
    /// rather than the block growing a second entry condition. Guarded by mutex_.
    std::optional<int> zmod_last_chan_;
    /// Set once a status frame carries `ifs` or `ifs_materials` - the
    /// standalone IFS module's objects. From then on the module owns the
    /// printer: every ZMOD-specific poll (Adventurer5M.json HTTP, GET_ZCOLOR)
    /// and write (write_adventurer_json / _IFS_VARS) stands down, and the ops
    /// dispatch the module's own macros (IFS_LOAD / IFS_UNLOAD / IFS_EJECT /
    /// IFS_SET_MATERIAL / T<n>). Mirrors zmod_status_live_: atomic because the
    /// poll stand-down gates read it unlocked.
    std::atomic<bool> ifs_module_live_{false};
    /// zMod's purge-bin macros. Set once by set_discovery() before start() and
    /// read-only afterwards, so any thread may read it unlocked.
    BinPurgeMacros bin_purge_macros_;
    /// The print start takes this print's tool map (print_start_params()). Set
    /// once by set_discovery() before start() and read-only afterwards.
    bool print_start_takes_tool_slots_ = false;
    /// Z-Mod's built-in AFC is on, so a pick also updates its lane map with
    /// SET_MAP (only that emulation defines the command). Set by set_discovery().
    bool keeps_afc_lane_map_ = false;
    /// The objects list names a firmware that may write lane_data itself, so
    /// the lane record store waits for its answer before it opens
    /// (helix::lane_writer). Set by set_discovery() before start().
    bool lane_writer_awaited_ = false;
    /// Status objects carrying that answer, asked for by on_started()'s query.
    /// Set by set_discovery() before start().
    std::vector<std::string> lane_writer_objects_;
    /// The firmware's answer the store was opened for. Main thread.
    std::optional<bool> firmware_writes_lane_records_;
    /// Per slot, the identity the firmware states in its status; on a firmware
    /// that writes lane_data its spool link, vendor and name are firmware
    /// readings. The status carries them in the same frame as an edit's type
    /// and color. Guarded by mutex_.
    std::map<int, helix::lane_writer::SlotIdentity> firmware_identities_;
    /// Bumped at every start and stop of the ask for who writes lane_data, so
    /// a reply or retry of an earlier session does nothing. Main thread.
    uint64_t lane_writer_session_ = 0;
    /// An ask found Klipper not ready; notify_klippy_ready asks again. Main
    /// thread.
    bool lane_writer_waits_for_klippy_ = false;
    /// The carry-over into the private store: the extras of the lane_data
    /// records HelixScreen wrote (nullopt until lane_data is read), and whether
    /// the private store's first read came back empty (nullopt until it lands).
    /// Guarded by mutex_.
    std::optional<std::unordered_map<int, helix::ams::FilamentSlotOverride>> own_lane_extras_;
    std::optional<bool> private_store_empty_;
    bool lane_extras_carried_ = false;
    /// Last `active_channel` an `ifs` frame actually carried (1-based; 0 =
    /// none), re-supplied into Ports-only diff frames for the same reason
    /// zmod_last_chan_ exists. Guarded by mutex_.
    std::optional<int> module_last_chan_;
    /// True while the SELECTING in system_info_.action was set by
    /// apply_zmod_change_macro, so only that source clears it. Guarded by mutex_.
    bool zmod_change_owns_action_ = false;
    /// Whether that change started while a job held the machine. Guarded by mutex_.
    bool zmod_change_in_job_ = false;
    /// Klipper's idle_timeout has read Printing since that change started.
    /// Guarded by mutex_.
    bool zmod_change_saw_busy_ = false;
    /// A change that aborts mid-chain never reaches END_CHANGE_FILAMENT, so
    /// last_data.channel stays set. Once released for that, the channel is
    /// ignored until it next reads idle. Guarded by mutex_.
    bool zmod_change_stale_ = false;

    /// Give up a Z-Mod change's SELECTING: action back to IDLE, channel
    /// ignored until it reads idle again. Caller holds mutex_.
    void release_zmod_change_locked(const char* reason);

    // Resolved on-disk path of Adventurer5M.json when helix-screen runs on the
    // same host as Moonraker. Empty string means "fall back to Moonraker HTTP
    // upload" — either we're remote, the file isn't where we expect it, or the
    // path isn't writable. Set once during on_started() via
    // detect_local_adventurer_json_path(); never mutated thereafter.
    std::string local_adventurer_json_path_;

    // Per-slot previous firmware color (NOT the override-masked value).
    // Used to detect external color/material edits (Mainsail console, AD5X
    // LCD, native zmod dialog) so we can refresh the Moonraker DB lane_data
    // entry that OrcaSlicer reads. Empty = first observation (baseline,
    // never triggers a sync). observed_color == 0 is ignored as "no reading"
    // and does not update the baseline.
    //
    // Startup safety: on_started() loads overrides_ from Moonraker DB BEFORE
    // any firmware parse runs, and last_firmware_color_ stays empty until the
    // first parse — so the startup window can't flag the initial observation
    // as an external edit. The map records only what parses read; an edit
    // never touches it. When firmware echoes an edit back, that delta copies
    // the edit's colour and type into the record like any other firmware change.
    //
    // Access is always under mutex_ (written/read from update_slot_from_state
    // -> check_external_color_change, which runs under the lock).
    std::unordered_map<int, uint32_t> last_firmware_color_;
    // Per-slot previous firmware MATERIAL, mirroring last_firmware_color_.
    // Drives check_external_type_change so a type-only firmware edit refreshes
    // a non-locked override. Same lock discipline and baseline semantics as
    // last_firmware_color_; empty string = first observation / no reading.
    std::unordered_map<int, std::string> last_firmware_material_;

    // Bumped by sync_override_to_firmware_locked on every accepted external
    // edit (color or material delta detected for a present slot, lane_data
    // save_async issued). parse_adventurer_json snapshots the count around
    // its per-slot loop and uses the delta to decide whether to also mirror
    // colors_/materials_ into the lessWaste/bambufy plugin's _IFS_VARS
    // save_variables — those don't self-sync against zmod's
    // Adventurer5M.json, so without the mirror the plugin's runout-recovery
    // and smart-purge logic operate on stale data. Wraps on overflow which
    // is fine — the comparison is `>`, not equality. Always accessed under
    // mutex_.
    size_t external_sync_count_ = 0;

    // Slots whose firmware change was seen before the first lane record read,
    // when the record could not take it; on_lane_records_read_locked() copies
    // the current reading then. Under mutex_.
    std::set<int> record_copy_owed_;
    // A copy made at the record read changed the record, so the next
    // Adventurer5M.json parse pushes _IFS_VARS. Under mutex_.
    bool ifs_vars_push_owed_ = false;

    // Note: uses inherited lifetime_ from AmsSubscriptionBackend (not shadowed).
};

} // namespace helix

#endif // HELIX_HAS_IFS
