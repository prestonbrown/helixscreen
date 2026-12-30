// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#if HELIX_HAS_SNAPMAKER

#include "ams_edit_follow_up.h"
#include "ams_engine_backend.h"
#include "ams_firmware_spool_link.h"
#include "ams_insert_signals.h"
#include "ams_print_routing.h"
#include "ams_runout_other_head.h"
#include "ams_runout_reload.h"
#include "ams_step_model.h"
#include "ams_tool_park.h"
#include "core/timer_guard.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"
#include "lane_observation.h"
#include "snapmaker_channel_state.h"
#include "snapmaker_feed_mode.h"
#include "snapmaker_print_preferences.h"
#include "snapmaker_status_parse.h"

#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

class SnapmakerTestAccess;
class SnapmakerRealtimeTestAccess;
class FileStartFactsLoader;
struct FileStartFacts;
class RunoutScopeTestAccess;

/**
 * @file ams_backend_snapmaker.h
 * @brief Snapmaker U1 SnapSwap toolchanger backend
 *
 * The Snapmaker U1 is a 4-toolhead printer with custom Klipper extensions.
 * Each extruder has state fields (park_pin, active_pin, activating_move)
 * and RFID tags provide filament info per channel.
 *
 * Klipper Objects:
 * - extruder0..3 with custom fields: state, park_pin, active_pin,
 *   activating_move, extruder_offset, switch_count, retry_count, error_count
 * - filament_detect with info/state per channel and filament_feed left/right
 * - toolchanger, toolhead, print_task_config
 *
 * Path topology is PARALLEL (each tool has its own independent path).
 */

class AmsBackendSnapmaker : public AmsEngineBackend,
                            public helix::IStepOperation,
                            public helix::IInsertSignals,
                            public helix::IPrintRouting,
                            public helix::IRunoutOtherHead,
                            public helix::IRunoutReload,
                            public helix::IToolPark,
                            public helix::IFirmwareSpoolLink,
                            public helix::IEditFollowUp {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IInsertSignals>()) {
            return static_cast<helix::IInsertSignals*>(this);
        }
        if (tag == helix::type_tag<helix::IStepOperation>()) {
            return static_cast<helix::IStepOperation*>(this);
        }
        if (tag == helix::type_tag<helix::IPrintRouting>()) {
            return static_cast<helix::IPrintRouting*>(this);
        }
        if (tag == helix::type_tag<helix::IRunoutOtherHead>()) {
            return static_cast<helix::IRunoutOtherHead*>(this);
        }
        if (tag == helix::type_tag<helix::IRunoutReload>()) {
            return static_cast<helix::IRunoutReload*>(this);
        }
        if (tag == helix::type_tag<helix::IToolPark>()) {
            return static_cast<helix::IToolPark*>(this);
        }
        if (tag == helix::type_tag<helix::IFirmwareSpoolLink>()) {
            return static_cast<helix::IFirmwareSpoolLink*>(this);
        }
        if (tag == helix::type_tag<helix::IEditFollowUp>()) {
            return static_cast<helix::IEditFollowUp*>(this);
        }
        return AmsEngineBackend::capability(tag);
    }

    AmsBackendSnapmaker(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    ~AmsBackendSnapmaker() override;

    /// The status objects the SnapSwap backend pushes: RFID filament, feed modules,
    /// task config, extruder state, and the batch-feed macro when the firmware has it.
    /// Empty unless @p hw detected the Snapmaker filament system.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::SNAPMAKER;
    }

    // Four physical heads, up to 32 logical tools: [0,1,2,3,0,0,...]. Static because
    // AmsBackendMock answers with it too.
    [[nodiscard]] static helix::FirmwareRouting default_routing() {
        return helix::FirmwareRouting::fixed_heads(kNumTools, 0);
    }

    [[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override {
        return default_routing();
    }

    /// @p extruder_map (extruder_map_table) while @p extruders_used says a task is configured,
    /// else empty for "no opinion": idle, the table reads an identity that is no print's routing.
    /// Static so the mock gates the same way.
    [[nodiscard]] static std::vector<int> task_routing(const std::vector<bool>& extruders_used,
                                                       const std::vector<int>& extruder_map);

    [[nodiscard]] bool tool_change_running() const override;
    /// Re-words a standing channel fault ("Lane 2: Load failed") in the new language.
    void refresh_translated_texts() override;

    // Load: Home, Select, Feed, Heat, Extrude, Purge. Unload: Home, Select, Heat, Retract.
    // classify_channel_state() maps the firmware's channel_state to the step.
    [[nodiscard]] OperationStepModel get_operation_step_model(StepOperationType op) const override;
    [[nodiscard]] lv_subject_t* get_operation_step_index_subject(StepOperationType op) override;

    /// One extruder per head, fed by the lane of the same index.
    [[nodiscard]] std::optional<int> slot_for_extruder(int extruder_idx) const override {
        return head_source_slot(extruder_idx, get_system_info());
    }

    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::PARALLEL;
    }

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // Spools mount on the sides of the machine and feed through bowdens: there is no tray to
        // draw.
        t.has_physical_tray = false;
        // PARK_EXTRUDER docks every head, and a load feeds filament rather than mounting a tool.
        t.carriage_can_be_empty = true;
        t.supports_auto_heat_on_load = true;
        // AUTO_FEEDING UNLOAD=1 heats; the bare INNER_FILAMENT_UNLOAD does not
        // (unload_heats_hotend()).
        t.supports_auto_heat_on_unload = true;
        // Resume runs AUTO_FEEDING before RESUME, so it alone recovers a runout.
        t.recovers_filament_on_resume = true;
        // The U1 drives load and unload itself, so an idle lane going empty needs no one.
        t.should_suppress_idle_runout_modal = true;
        // SET_PRINT_USED_EXTRUDERS is refused mid-print. Sent on every start, remap or not:
        // without it the slicer's own feed runs on heads the print does not use, and an empty one
        // cancels it.
        t.requires_preprint_send = true;
        // Each head's feed state machine recovers itself; there is nothing for Reset to clear.
        t.supports_reset = false;
        // channel_state stays idle between AUTO_FEEDING being accepted and the
        // firmware's first homing step.
        t.holds_optimistic_action = true;
        // Each head has its own lane, so an unload is never the first half of a swap.
        t.unloads_stand_alone = true;
        // The U1's own screen says "Feeder 1" where filament enters and "Toolhead 1" where it
        // prints.
        t.lane_noun = helix::ui::LaneNoun::Feeder;
        t.tool_noun = helix::ui::LaneNoun::Toolhead;
        // The firmware's reset_print_info() does this at every print end: complete, cancel or
        // error.
        t.print_routing_resets_to_identity = true;
        // Selecting a slot sends `T{n}`, which moves the carriage.
        t.select_slot_moves_toolhead = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    /// One head per extruder, each fed by the lane of the same index.
    [[nodiscard]] int filament_head_count() const override {
        return kNumTools;
    }
    [[nodiscard]] std::optional<int> head_for_slot(int slot) const override {
        if (slot < 0 || slot >= kNumTools) {
            return std::nullopt;
        }
        return slot;
    }
    [[nodiscard]] std::optional<int> head_source_slot(int head,
                                                      const AmsSystemInfo&) const override {
        return head_for_slot(head);
    }
    /// Loaded to the nozzle, or parked in the toolhead short of it: either way
    /// an unload has filament to act on.
    [[nodiscard]] std::optional<bool> head_has_filament(int head) const override;

    /// The firmware runs the four feeders one after another itself.
    [[nodiscard]] int max_heads_per_filament_op() const override {
        return kNumTools;
    }

    // FEED_AUTO homes and heats to the lane's material itself.
    [[nodiscard]] bool delegates_homing_to_printer() const override {
        return true;
    }

    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// Every feeder's port sensor sits at the top of its tube: the lane's
    /// entry sensor, read as PREP. A head fed from upstream has none of its
    /// own (head_is_upstream_fed_locked()).
    [[nodiscard]] bool slot_has_prep_sensor(int slot_index) const override;
    [[nodiscard]] helix::RunoutReload runout_reload(int head) const override;
    [[nodiscard]] bool feeder_refilled(int head) const override;

    /// Pending while an insert waits for the tag reader, then the reader's verdict.
    [[nodiscard]] InsertIdentity slot_insert_identity(int slot_index) const override;

    /// The port sensor alone: a tool parking also moves the slot status, with no spool going in.
    [[nodiscard]] std::optional<bool> slot_insert_presence(int slot_index) const override;

    // The channel_state latch, not the toolhead switch: a firmware unload retracts the tip about
    // 70 mm, so the switch still reads filament after one.
    [[nodiscard]] bool slot_has_filament_at_toolhead(int slot_index) const override;

    // The toolhead switch reads filament while the latch says not loaded: after a firmware unload,
    // and after filament was pushed to the nozzle by plain extrusion. A failed load whose lane
    // still holds filament counts too, since an unload clears the stub it may have left.
    [[nodiscard]] bool slot_filament_parked_in_toolhead(int slot_index) const override;

    // Each head's own loaded state, not derived from current_slot.
    [[nodiscard]] bool slot_is_actively_loaded(int slot_index) const override;

    /// Each channel's feeder fields as last reported.
    struct ChannelSnapshot {
        std::string state;        ///< channel_state, e.g. "load_finish"
        std::string action_state; ///< channel_action_state: last op step, kept at rest
        /// An op outcome channel_action_state reported while the channel still
        /// showed a step under way, applied when it settles.
        std::string pending_outcome;
        std::string error{"ok"}; ///< channel_error
        bool filament_detected{false};
        /// The sensor at the head's extruder, nullopt until a frame reports it.
        std::optional<bool> at_extruder;
        bool module_exist{false};
        bool disable_auto{false};
        /// A frame has carried module_exist, so module_exist is the firmware's word.
        bool module_reported{false};
        /// A frame has carried disable_auto, so the head's Auto loading is known.
        bool auto_reported{false};
        /// The head's filament_motion_sensor `enabled` flag, from the sensor objects: a feeder
        /// frame carries the previous value forward.
        bool sensor_enabled{false};
        /// A frame said the sensor is off: its reading is no runout, and FEED_AUTO
        /// feeds nothing without it.
        bool sensor_off{false};
    };

    [[nodiscard]] ChannelSnapshot channel_snapshot(int slot_index) const;

    /// A head with no feeder, its feeder out of automatic mode, or filament that bypassed the
    /// feeder loads by hand (#2000).
    [[nodiscard]] HeadFilamentOps head_filament_ops(int head) const override;

    /// No feeder, or a feeder out of automatic mode. False until a frame says either.
    [[nodiscard]] static bool feeder_absent(const ChannelSnapshot& snap) {
        return (snap.module_reported && !snap.module_exist) || snap.disable_auto;
    }

    /// A feeder that is there with its Auto loading off, which the user can turn on.
    [[nodiscard]] static bool auto_load_off(const ChannelSnapshot& snap) {
        return snap.disable_auto && !(snap.module_reported && !snap.module_exist);
    }

    /// Only a settled, fault-free channel in automatic mode with its motion sensor armed takes an
    /// operation, in the direction its state allows.
    [[nodiscard]] FilamentOpEligibility slot_op_eligibility(int slot_index, bool load) const final;

    /// False for the bare INNER_FILAMENT_UNLOAD, sent when no slot resolves.
    [[nodiscard]] bool unload_heats_hotend(int slot_index) const override;

    [[nodiscard]] bool supports_tool_park() const override {
        return true;
    }
    AmsError park_active_tool() override final {
        return run_park_active_tool(supports_tool_park());
    }

    // A present lane with the load latch set, on any head. Filament retracted from the nozzle
    // reads present too, so presence alone would not do.
    [[nodiscard]] bool can_unload_from_toolhead(int slot_index) const override;

    /// Also forgets each channel's last frame and the batch: the next full frame is a fresh start.
    void on_klipper_restarted() override;

    // A Terminal pause answers RESUME_REQUIRES_RESTART. A head whose last load is unconfirmed
    // holds RESUME: resuming on it retries the load, on any other head is refused. After a runout
    // AUTO_FEEDING refeeds the active head first. Otherwise the record of every used head that
    // names no type is written, since the firmware refuses RESUME without it. @p on_ready always
    // runs on the main thread.
    void prepare_for_resume(int slot_index, ResumeReadyCallback on_ready) override;

    // The refusal of a RESUME for a head with no material comes only as an uncoded `!!` line. The
    // generic classifier would offer Resume for it, which the firmware refuses again on every tap.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// A feeder reporting a failure now, on a head the print uses (any, when @p tools_used is
    /// empty), that an automatic feeder serves and whose lane counts. "no_filament" alone is an
    /// empty feeder, not a fault.
    [[nodiscard]] std::optional<std::string>
    live_fault_text(const std::set<int>& tools_used) const override;

    /// A coded fault in @p raw_line that the U1 table words, worded with the
    /// head named and a feeder failure's ways on; nullopt for any other line.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_coded_fault(const std::string& raw_line, const helix::ClassifyContext& ctx) const;

    // The map goes out as print_task_config gcode before PRINT_START; the file is not rewritten.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::PrePrintSend;
    }

    /// A head with a real RFID card: the firmware takes no record write without FORCE, and the
    /// record is left to the tag.
    [[nodiscard]] bool tag_owns_filament_record(int slot_index) const override;

  protected:
    /// filament_color_rgba carries the alpha the backend reads and writes.
    [[nodiscard]] bool firmware_states_translucency() const override {
        return true;
    }

  public:
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;

    // The spool name goes back to the tag's product line. Brand, color name and total weight come
    // from the tag and stay.
    void after_override_cleared_locked(int slot_index, SlotInfo& slot) override;
    /// A store opened anew may hold a `loaded` the last connection failed to save.
    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore&) override {
        record_loaded_followed_ = {};
    }

    // The print_task_config lines to send before a print, newline-joined, empty for no tools. @p
    // remap names only the tools the user moved; the rest take default_routing(), and a tool that
    // has no head there is left out of the map.
    [[nodiscard]] std::string build_preprint_gcode(const std::set<int>& tools_used,
                                                   const std::map<int, int>& remap) const override;

    /// A restart's cancel and start can reach this backend as one unbroken print; this begins the
    /// new print's state.
    void note_print_start_from_here() override;

    /// SET_PRINT_USED_EXTRUDERS for the default heads, no map, plus the per-print unload choice.
    /// Only the unload choice while the firmware's map differs from its default for a used tool: a
    /// map a failed start left pending would route them elsewhere.
    [[nodiscard]] std::string
    build_unrouted_preprint_gcode(const std::set<int>& tools_used) const override;

    /// build_preprint_gcode() without the unload choice. Static because the mock sends the same
    /// bytes.
    [[nodiscard]] static std::string preprint_gcode(const std::set<int>& tools_used,
                                                    const std::map<int, int>& remap);

    /// `SET_PRINT_USED_EXTRUDERS EXTRUDERS=<heads>`, ascending.
    [[nodiscard]] static std::string used_extruders_line(const std::set<int>& heads);

    /// Which lines of a filament record write to send.
    enum class RecordLines { Both, Identity, Color };

    /// Writes @p slot's identity into head @p head's print_task_config record: one line for
    /// vendor, type and subtype, one for color. Empty when the slot names no material or one that
    /// is not safe to send. @p force adds FORCE=1, which a head the firmware calls official
    /// requires. @p spool_id is the Spoolman spool the head keeps: with SpoolLink installed a line
    /// that names none sets it to 0. Wording: FILAMENT_BACKEND_SNAPMAKER_U1.md.
    [[nodiscard]] static std::string
    build_filament_config_gcode(int head, const SlotInfo& slot, bool force = false,
                                RecordLines lines = RecordLines::Both,
                                const std::string& kept_subtype = {}, int spool_id = 0);

    /// SpoolLink's command that links @p head to a Spoolman spool, 0 to unlink. It writes the
    /// head's record itself, and ties or unties a seated card.
    [[nodiscard]] static std::string link_spool_gcode(int head, int spool_id);

    /// Sets the Spoolman spool on @p head's record, 0 for none, and nothing
    /// else: a seated card keeps the spool it is tied to in Spoolman.
    [[nodiscard]] static std::string head_spool_gcode(int head, int spool_id);

    [[nodiscard]] std::optional<int> firmware_spool_to_link(int slot_index) const override;

    /// Asks whether to remember the head's card for the spool just linked, unless it is tied to
    /// it.
    [[nodiscard]] std::optional<EditFollowUp> edit_follow_up(int slot_index, const SlotInfo& before,
                                                             const SlotInfo& after) const override;
    /// Links through SpoolLink, which ties the card. Allowed during a print: nothing moves and the
    /// flow calibration stays.
    AmsError run_edit_follow_up(int slot_index, const SlotInfo& before,
                                const SlotInfo& after) override;

    /// The feed script for @p slots in the order given: one AUTO_FEEDING line each, or with @p
    /// use_batch_macro the AUTO_FEEDING_BATCH form, whose START and END lines own preheat and
    /// restoring the targets.
    [[nodiscard]] static std::string batch_feed_gcode(const std::vector<int>& slots, bool load,
                                                      bool use_batch_macro = false);

    /// Caches whether the batch macro is there. Runs before start(): the frames read it.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    /// The batch sent and how far it has got: active until every head reached its end state or one
    /// failed.
    struct BatchPlan {
        std::vector<int> heads; ///< in dispatch order
        bool load{false};
        size_t cursor{0}; ///< how many heads have reached their terminal state
        bool active{false};
        /// Translated when sent: a frame only formats them.
        std::string direction_label; ///< "Load" / "Unload"
        std::string of_label;        ///< "of", as in "Load 2 of 4"
    };

    /// All defaults when no batch was sent.
    [[nodiscard]] BatchPlan batch_plan() const;

    /// Lets connect-time cleanup tell a live batch from one an earlier session left behind.
    [[nodiscard]] bool filament_batch_in_flight() const override {
        return batch_plan().active;
    }

    /// Sends AUTO_FEEDING_BATCH ACTION=END. A line that raises ends the script before its own END,
    /// and the firmware then refuses every print start and resume. No-op without the macro.
    void end_firmware_batch();

    /// The current print's tool -> head routing; empty for "no opinion". Mapping support stays off
    /// in the capabilities: remaps go out with the pre-print send, not through set_tool_mapping().
    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// What a reprint replays: last_task_extruder_map_.
    [[nodiscard]] std::vector<int> last_print_tool_mapping() const override;

    /// The stored print preferences as last reported. A copy: every frame rewrites the member.
    [[nodiscard]] snapmaker::PrintPreferences print_preferences() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return print_preferences_;
    }

    [[nodiscard]] std::optional<helix::runout_other_head::RunoutFacts>
    runout_other_head_facts(int runout_head) const override;

    /// The Print Behavior section shown on the AMS device-operations overlay.
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;

    /// One row per preference the firmware reports, and an Auto loading toggle per head. Nozzle
    /// size and flow type are in the toolhead settings overlay instead (change_nozzle()).
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;

    /// The device section the print preferences and Auto loading rows sit in.
    static constexpr const char* kPrintPrefsSection = "print_prefs";
    /// Each head's Auto loading row id: this prefix, then the head number.
    static constexpr std::string_view kAutoLoadActionPrefix = "snapmaker_auto_load_t";

    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

    /// Sends the firmware's per-head nozzle call and reports its answer, a refusal in its own
    /// words.
    AmsError change_nozzle(const nlohmann::json& params, DeviceActionDone on_done) override;

    /// The saved unload-at-end list as one SET_PRINT_PREFERENCES line, 0 for every soft head;
    /// empty until the toolheads are reported. The firmware clears its list when a print ends, so
    /// every start sends it. @p print_running adds the FORCE a running print needs.
    [[nodiscard]] std::string end_unload_gcode(bool print_running = false) const;

    /// The unload-at-end list for a print some other client started.
    [[nodiscard]] std::string standing_print_gcode() const override;

    /// Per head, whether it holds soft filament. The firmware's own flag covers only the types its
    /// table names, so the slot's material counts too.
    [[nodiscard]] std::vector<bool> soft_heads() const;

    /// The command one action sends, empty for an id that is not ours.
    [[nodiscard]] std::string build_preference_gcode(const std::string& action_id,
                                                     const std::any& value) const;

    /// Ends a toolhead offset calibration run in progress, so the printer is
    /// not left holding the calibration state with heaters on.
    void before_disconnect() override;

    /// Endless Spool is the firmware's auto-replenish: it picks the backup head itself.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

  protected:
    /// Unit 0's name: the U1's own name for its four heads and their feeders.
    static constexpr const char* kUnitName = "SnapSwap";

    /// SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0|1.
    AmsError apply_endless_spool_enabled(bool enabled) override;

    // Extension points for hardware hung off the U1's heads. Each default is the stock U1's
    // answer.

    /// @p head is fed through a bowden from another unit. Its port sensor is then that unit's
    /// gate: no PREP sensor, no insert to judge.
    [[nodiscard]] virtual bool head_is_upstream_fed_locked(int head) const {
        (void)head;
        return false;
    }

    /// A channel reaching preload_finish straight from an unload ends that unload. A stock unload
    /// ends at unload_finish.
    [[nodiscard]] virtual bool preload_finish_ends_unload_locked(int head) const {
        (void)head;
        return false;
    }

    /// Reads the extension's own status objects, ahead of the U1's sections so that they see this
    /// frame's answers. Sets @p changed when it moved anything published.
    virtual void apply_extension_locked(const nlohmann::json& status, bool& changed) {
        (void)status;
        (void)changed;
    }

    /// Runs after the U1's sections, when this frame's head state is known.
    virtual void finish_extension_locked(bool& changed) {
        (void)changed;
    }

    /// The extension's answer to "loaded to the nozzle"; nullopt leaves it to the channel_state
    /// latch.
    [[nodiscard]] virtual std::optional<bool> head_loaded_override_locked(int head) const {
        (void)head;
        return std::nullopt;
    }

    /// The extension's answer when it has one, else the channel_state latch.
    [[nodiscard]] bool head_loaded_locked(int head) const {
        if (head < 0 || head >= kNumTools) {
            return false;
        }
        return head_loaded_override_locked(head).value_or(
            loaded_at_toolhead_[static_cast<size_t>(head)]);
    }

    /// The channel_state latch alone, whatever the extension answers.
    [[nodiscard]] bool load_latch_locked(int head) const {
        return head >= 0 && head < kNumTools && loaded_at_toolhead_[static_cast<size_t>(head)];
    }

    /// As last reported, "" before any.
    [[nodiscard]] const std::string& channel_state_locked(int head) const;
    [[nodiscard]] std::optional<bool> at_extruder_locked(int head) const;
    /// Printing or paused.
    [[nodiscard]] bool print_in_progress_locked() const;

    void on_started() override;
    void on_lane_records_read_locked() override;
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS Snapmaker]";
    }
    [[nodiscard]] std::optional<AmsAction> step_action_locked() const override;

    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;
    void on_job_started_locked(const JobRequest& want, const JobPlan& plan) override;
    void on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) override;
    [[nodiscard]] JobVerdict judge_job_locked(const JobPlan& plan, JobOutcome outcome) override;
    [[nodiscard]] std::chrono::seconds action_budget(AmsAction action) const override;
    void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) override;
    void on_stopped() override;
    /// Type and color go to print_task_config, the head's firmware record: RESUME refuses a used
    /// head whose record names no type, and the stock screen and slicers read the spool from it.
    /// Each write resets the head's flow calibration, so while a print or the offset calibration
    /// holds the heads an edit that needs one is refused.
    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;
    /// The temperatures the head's tag states, which no lane source carries.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;
    /// Spool, name, weights, brand and temperatures. Type and color wait for the firmware's echo.
    void record_edit_locked(int slot_index, const SlotInfo& edited) override {
        persist_record_beside_firmware_locked(slot_index, edited);
    }

    /// A feed of @p slot_index (-1 for none in particular) as a job. The firmware sequences and
    /// homes the feed itself, reports each step in channel_state, and raises its own coded line
    /// when it fails.
    static void fill_feed_plan(JobPlan& plan, std::string gcode, bool load, int slot_index);
    /// The head a feed of @p slot_index drives.
    [[nodiscard]] virtual int fed_head_locked(int slot_index) const {
        return slot_index;
    }
    /// slot_op_eligibility() for a caller that holds mutex_.
    [[nodiscard]] virtual FilamentOpEligibility slot_op_eligibility_locked(int slot_index,
                                                                           bool load) const;
    /// No batch is verified any more.
    void forget_batch_locked() {
        batch_.active = false;
    }

  private:
    // Every member below is guarded by mutex_, and every *_locked() is called with it held,
    // except where a comment says main thread.
    friend class SnapmakerTestAccess;
    friend class SnapmakerRealtimeTestAccess;
    friend class RunoutScopeTestAccess;

    static constexpr int kNumTools = 4;

    /// How a head's record is written: with FORCE=1 or not, and which lines.
    struct RecordWrite {
        bool force = false;
        RecordLines lines = RecordLines::Both;
        /// The sub-type the head keeps when the edit names no product line.
        std::string kept_subtype;
        /// The Spoolman spool the write leaves on the head, 0 for none.
        int spool_id = 0;
    };

    /// A refeed whose AUTO_FEEDING answered OK before a frame named its outcome.
    struct RefeedWait {
        int slot = -1;
        ResumeReadyCallback on_ready;
    };

    /// What one status frame decides, acted on by dispatch_effects() once mutex_ is released, and
    /// what its sections hand to each other.
    struct FrameEffects {
        bool changed = false;
        /// What the feed channels are doing: LOADING, UNLOADING, ERROR or IDLE. A frame that
        /// says nothing of it leaves what the last one said.
        AmsAction action = AmsAction::IDLE;
        /// Published to AmsState once (#991).
        bool port_present_changed = false;
        /// Lanes that reached "unload_finish".
        std::vector<int> unloaded_lanes;
        /// Inserts no tag vouches for.
        std::vector<int> unverified_insert_lanes;
        /// The head that failed the batch: ACTION=END goes out after mutex_ is released.
        int batch_failed_head = -1;
        std::string batch_failed_state;

        /// What this frame read off each channel's spool. A default entry means it carried no tag
        /// reading, which the insert rule takes as no signal.
        std::array<helix::ams::SpoolEvidence, kNumTools> observed_evidence{};
        /// A head at work this frame.
        int in_progress_head = -1;
        bool batch_retired = false;
        std::vector<std::pair<int, std::string>> official_repairs;
        std::vector<std::pair<int, std::string>> record_restores;
        /// The head a refeed waits on reached a settled state this frame.
        bool refeed_settled = false;
        /// The print's first printing frame: its file's heads are checked for one the firmware
        /// will not load.
        bool check_used_heads = false;
        std::string check_used_heads_file;
        uint32_t check_used_heads_print = 0;
        /// persisted_records_ changed: written to the store outside mutex_.
        bool persist_running_records = false;
    };

    void dispatch_effects(const FrameEffects& fx);

    // The sections of one status frame, in the order they are applied.
    void apply_extruders_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    void apply_active_tool_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    void apply_filament_detect_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    void apply_rfid_entry_locked(int slot_index, const SnapmakerRfidInfo& rfid, FrameEffects& fx);
    /// Keeps this entry as the channel's tag reading and lays the tag's several colors onto @p
    /// slot unless the lane declares a color.
    void record_tag_reading_locked(int slot_index, const SnapmakerRfidInfo& rfid,
                                   const helix::ams::Observation& cache, SlotInfo& slot);
    void apply_feed_channels_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    void apply_feed_channel_locked(const snapmaker::FeedChannelDelta& channel, FrameEffects& fx);
    /// The feed-port flag: its false -> true edge is an insert into the channel.
    void apply_port_presence_locked(int slot_index, bool detected, FrameEffects& fx);
    /// Step-bar phase, working head and the load latch.
    void apply_channel_progress_locked(int slot_index, const std::string& state,
                                       const snapmaker::ChannelStateInfo& info, FrameEffects& fx);
    /// Whether a failure reported on lane @p i counts: the lane holds filament, is the active
    /// head's, or a feed is under way. An idle empty lane reports "no_filament" for no reason.
    [[nodiscard]] bool lane_counts_for_fault_locked(int i, AmsAction op_action) const;
    void apply_channel_outcome_locked(int slot_index, const std::string& op_state,
                                      const snapmaker::ChannelStateInfo& op_info,
                                      const std::string& error, bool outcome_is_new,
                                      FrameEffects& fx);
    /// The stored preferences, the routing, and each head's filament record.
    void apply_print_task_config_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    void apply_task_routing_locked(const snapmaker::PrintTaskConfigDelta& ptc, FrameEffects& fx);
    void apply_task_slot_identity_locked(const snapmaker::PrintTaskConfigDelta& ptc,
                                         FrameEffects& fx);
    void apply_task_spool_ids_locked(const snapmaker::PrintTaskConfigDelta& ptc, FrameEffects& fx);
    /// The per-tool runout sensors: enabled flag and filament present/runout.
    void apply_toolhead_sensors_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    /// Derives what no single section owns, and paints the lanes.
    void converge_locked(FrameEffects& fx);
    /// filament_loaded and the active head's LOADED status.
    void derive_active_tool_loaded_locked(FrameEffects& fx);
    /// A slot whose runout sensor reports no filament is AVAILABLE, not LOADED.
    void demote_runout_slots_locked(FrameEffects& fx);
    /// Keeps hand_fed_head_: a hand push raises the toolhead switch over an empty port, where a
    /// runout or an unload empties the port under a switch already raised. The port cannot see
    /// that filament, so the slot reads AVAILABLE over the lane model's EMPTY.
    void converge_hand_fed_slots_locked(FrameEffects& fx) {
        for (int i = 0; i < kNumTools; ++i) {
            const bool raised = toolhead_switch_reported_[i] && sensor_filament_present_[i];
            if (port_sensor_filament_present_[i] || head_loaded_locked(i) ||
                head_is_upstream_fed_locked(i)) {
                hand_fed_head_[i] = false;
            } else if (raised && !switch_was_raised_[i] && feed_presence_seen_[i]) {
                hand_fed_head_[i] = true;
            }
            if (feed_presence_seen_[i]) {
                switch_was_raised_[i] = raised;
            }
            auto* slot = system_info_.units[0].get_slot(i);
            if (slot && slot->status == SlotStatus::EMPTY && fed_past_feeder_locked(i)) {
                slot->status = SlotStatus::AVAILABLE;
                fx.changed = true;
            }
        }
    }
    /// Override layering and the lane-model ingest, once per slot.
    void converge_lanes_locked(FrameEffects& fx);
    /// The lane record's `loaded` follows whether the lane holds filament; its identity stays.
    void follow_record_loaded_locked(int slot_index, bool present);
    /// What follow_record_loaded_locked() last matched each record to.
    std::array<std::optional<bool>, kNumTools> record_loaded_followed_{};
    /// The active tool's port presence.
    void track_active_port_present_locked(FrameEffects& fx);
    /// Retires an active batch plan the firmware reports no longer running.
    void apply_batch_state_locked(const snapmaker::StatusDelta& delta, FrameEffects& fx);
    /// The head at work, from the batch cursor or this frame's channels.
    void apply_working_slot_locked(FrameEffects& fx);
    /// Verifies the batch plan's cursor head against the op outcome.
    void advance_batch_locked(int slot_index, const std::string& op_state,
                              const snapmaker::ChannelStateInfo& op_info, FrameEffects& fx);

    /// print_task_config.extruder_map_table: logical tool -> head (32 entries, 4 heads), which the
    /// firmware's own runout replenish rewrites. Kept apart from system_info_.tool_to_slot_map,
    /// which says which head holds which spool. FILAMENT_BACKEND_SNAPMAKER_U1.md § "How `Tn`
    /// resolves to a physical head".
    std::vector<int> extruder_map_table_;

    /// print_task_config.extruders_used: all false means no task is configured, and only then is
    /// extruder_map_table_ not a routing.
    std::vector<bool> extruders_used_;

    /// extruder_map_table_ as last read while a task was configured, which is what a reprint
    /// follows: the firmware resets the table when a print ends.
    std::vector<int> last_task_extruder_map_;

    /// Merged across frames: one that omits a setting says nothing about it.
    snapmaker::PrintPreferences print_preferences_;

    /// Per-extruder cached state
    std::array<ExtruderToolState, kNumTools> extruder_states_;

    /// How long a sent T<n> keeps the carriage from reading empty if the head never reports.
    static constexpr std::chrono::seconds kToolChangeWindow{20};

    /// Tool of a T<n> not yet seen on the carriage, -1 for none. The old head docks before the new
    /// one reports, so every head briefly reads PARKED.
    int pending_tool_ = -1;
    std::chrono::steady_clock::time_point pending_until_{};

    /// A T<n> is pending, a head is in its activating move, or the action is SELECTING.
    [[nodiscard]] bool tool_change_in_flight_locked() const;

    /// The runout sensor in each toolhead, `filament_motion_sensor e0..e3_filament` or the switch
    /// form. True until a frame says otherwise: a head with no such sensor is no runout.
    std::array<bool, kNumTools> sensor_filament_present_{{true, true, true, true}};

    /// sensor_filament_present_[i] was reported. Its default means "no runout", not "filament
    /// here".
    std::array<bool, kNumTools> toolhead_switch_reported_{{false, false, false, false}};

    /// How far tool i's own lane holds filament.
    [[nodiscard]] PathSegment slot_segment_locked(int i) const;

    /// Filament in tool i's toolhead short of the nozzle.
    [[nodiscard]] bool parked_in_toolhead_locked(int i) const {
        return !head_loaded_locked(i) && toolhead_switch_reported_[i] &&
               sensor_filament_present_[i];
    }

    /// A failed load whose lane holds filament may have pushed some into the head.
    [[nodiscard]] bool load_failed_into_head_locked(int i) const {
        const ChannelSnapshot& snap = channel_snapshots_[i];
        return snap.state == "load_fail" && snap.filament_detected;
    }

    /// Filament pushed into tool i's toolhead past its feeder: a feed has nothing to drive.
    [[nodiscard]] bool fed_past_feeder_locked(int i) const {
        return hand_fed_head_[i] && parked_in_toolhead_locked(i);
    }

    /// The sensor at each feeder's port (filament_feed filament_detected), at the spool side.
    std::array<bool, kNumTools> port_sensor_filament_present_{{false, false, false, false}};

    /// Last value published for the active tool (#991), -1 for none.
    int last_published_port_present_ = -1;

    /// Filament is loaded to each head's nozzle, by channel_state: set at load_finish, cleared at
    /// unload_finish, wait_insert and preload_finish, kept through every other state. The toolhead
    /// switch cannot say it, since the tip stays in the toolhead after an unload.
    std::array<bool, kNumTools> loaded_at_toolhead_{{false, false, false, false}};

    /// What the standing fault's operation_detail was worded from, so that a language switch can
    /// word it again. Void once operation_detail no longer reads `shown`.
    struct ChannelFaultText {
        int lane = -1;
        bool from_error_token = false;
        std::string error;
        std::string op_state;
        std::string shown;
    };
    std::optional<ChannelFaultText> channel_fault_text_;

    /// filament_feed has reported this lane. Until then the port and latch arrays hold defaults,
    /// and presence is not filed from them.
    std::array<bool, kNumTools> feed_presence_seen_{{false, false, false, false}};
    /// The feeder's port has read empty since the head's last load_finish.
    std::array<bool, kNumTools> port_emptied_since_load_{{false, false, false, false}};
    /// Head i was fed by hand past its feeder and has not loaded through it since, so a runout
    /// leaves its feeder nothing to refeed. switch_was_raised_ is the edge memory.
    std::array<bool, kNumTools> hand_fed_head_{{false, false, false, false}};
    std::array<bool, kNumTools> switch_was_raised_{{false, false, false, false}};

    /// Frames since a spool went into the port with no tag verdict yet, 0 for none pending. The
    /// reader answers a frame or two after the port: tag evidence verifies the insert, an entry
    /// naming no tag asks for the spool, and so does no entry within kSnapPendingInsertPasses. A
    /// feed the firmware drives never starts it.
    std::array<int, kNumTools> pending_insert_passes_{{0, 0, 0, 0}};

    /// The reader's verdict on each channel's last insert.
    std::array<InsertIdentity, kNumTools> insert_verdict_{};

    /// Whether the tag reader named a spool, and the record's vendor and official flag. Each
    /// task_* value is print_task_config's own, unset until a frame carries it.
    std::array<std::optional<bool>, kNumTools> tag_names_identity_{};
    std::array<std::optional<std::string>, kNumTools> task_vendor_{};
    std::array<std::optional<bool>, kNumTools> task_official_{};

    /// As the firmware spells it, "NONE" or "" when unset. SlotInfo::material has the user's
    /// declaration over it.
    std::array<std::optional<std::string>, kNumTools> task_type_{};

    std::array<std::optional<uint32_t>, kNumTools> task_color_{};
    /// Alpha below FF: a translucent filament.
    std::array<bool, kNumTools> task_translucent_{};

    std::array<std::optional<std::string>, kNumTools> task_subtype_{};

    /// The color record Auto-Replenish compares.
    std::array<std::optional<snapmaker::ColorRecord>, kNumTools> task_color_multi_{};

    /// Each head's last record that named a filament while printing. The firmware clears a runout
    /// head's record by the frame that reports the pause, so only this still knows it. Frozen
    /// while paused, empty with no print.
    std::array<std::optional<helix::runout_other_head::FilamentRecord>, kNumTools>
        running_records_{};
    /// The record each head had when the pause began. Auto-Replenish compares against the
    /// firmware's own copy from before the runout, so a spool swapped in while paused must not
    /// change it.
    std::array<std::optional<helix::runout_other_head::FilamentRecord>, kNumTools> pause_records_{};
    /// Nullopt when the record names no vendor or type, or no color has arrived.
    [[nodiscard]] std::optional<helix::runout_other_head::FilamentRecord>
    task_record_locked(int head) const;
    void note_pause_records_locked(FrameEffects& fx);

    /// running_records_ in the settings store, for a process that starts into a paused print.
    /// Trusted only for the same file at a total_duration that has not gone back.
    struct PersistedRunningRecords {
        std::string file;
        double total_duration = 0.0;
        std::array<std::optional<helix::runout_other_head::FilamentRecord>, kNumTools> records{};
    };
    /// What the store holds; read on the first frame.
    std::optional<PersistedRunningRecords> persisted_records_;
    bool persisted_records_read_ = false;
    /// Main thread, without mutex_.
    void write_persisted_running_records();
    [[nodiscard]] static std::optional<PersistedRunningRecords> read_persisted_running_records();
    static void
    store_persisted_running_records(const std::optional<PersistedRunningRecords>& saved);

    /// print_stats.total_duration.
    std::optional<double> print_total_duration_;

    /// An official-flag repair went out this session.
    std::array<bool, kNumTools> official_repair_sent_{};

    /// The lane's declaration was written back since the record last named a type.
    std::array<bool, kNumTools> record_restore_sent_{};

    /// When that last went out, and how many times. A clear the firmware queued earlier can land
    /// after the write, so past kRecordRestoreSettle it goes again, kMaxRecordRestores in all.
    std::array<std::chrono::steady_clock::time_point, kNumTools> record_restore_sent_at_{};
    std::array<int, kNumTools> record_restores_made_{};
    static constexpr std::chrono::seconds kRecordRestoreSettle{5};
    static constexpr int kMaxRecordRestores = 3;
    void note_record_written_locked(size_t idx);

    /// The type and color this session's last edit wrote into the head's record: what
    /// official_flag_repairs_locked() may rewrite. While `unechoed`, the lane record still holds
    /// what the edit replaced, so a write-back states this instead. A frame naming
    /// `replaced_material` predates the edit; one naming any other type is another writer's and
    /// ends the wait.
    struct SentRecord {
        std::string material;
        uint32_t color_rgb = 0;
        bool translucent = false;
        bool unechoed = false;
        std::string replaced_material;
    };
    std::array<std::optional<SentRecord>, kNumTools> sent_record_{};

    /// Head @p head's edit the firmware has not stated yet, or null.
    [[nodiscard]] const SentRecord* unechoed_edit_locked(int head) const;
    /// Ends the wait once the record names the edit's type and color, or another writer's type.
    void settle_unechoed_edit_locked(size_t idx);
    /// The lane was cleared, or a spool went in since.
    void forget_unechoed_edit_locked(size_t idx);

    /// A spool went in after the lane's material was declared, so the declaration may name one
    /// that has left. The next user edit declares the spool in the port.
    std::array<bool, kNumTools> insert_since_declaration_{};

    /// The reader has shown a real card this session.
    std::array<bool, kNumTools> card_seen_{};

    /// print_stats.state from this backend's own frames.
    std::optional<std::string> print_state_;

    /// A load during this print ended without the feeder confirming it. The toolhead switch also
    /// reads "present" for filament short of the nozzle, so until a confirmed load Resume retries
    /// the load instead of sending RESUME. Cleared when the print ends and on a disconnect.
    std::array<bool, kNumTools> load_unconfirmed_{};

    /// This print's used heads have been checked.
    bool used_heads_checked_ = false;

    /// A restart that never left the print: the check waits for a frame naming the new file. A
    /// restart of the same file names none and goes unchecked.
    bool awaiting_restart_file_ = false;

    /// How long a refeed's OK waits for the head's next settled frame.
    static constexpr std::chrono::milliseconds kRefeedFrameWait{3000};

    std::optional<RefeedWait> refeed_wait_;

    /// A refeed was sent and has not been judged.
    bool refeed_in_flight_ = false;

    /// Ends refeed_wait_ at kRefeedFrameWait. Main thread.
    helix::ui::LvglTimerGuard refeed_wait_timer_;

    /// Counts prints, so that an answer about one print's file is dropped once it ends.
    uint32_t print_generation_ = 0;

    std::string print_filename_;

    /// Reads the running print's file for its tools. Main thread only.
    std::unique_ptr<FileStartFactsLoader> file_facts_;

    /// Stands in for that read in tests.
    std::function<void(const std::string& filename, std::function<void(std::set<int>)> on_tools)>
        file_tools_probe_;

    /// machine_state_manager.main_state.
    std::optional<int> main_state_;

    /// machine_state_manager.action_code: what the firmware does inside its main state (131 while
    /// its own Auto-Replenish resumes on another head).
    std::optional<int> action_code_;
    /// ActionCode.IDLE (machine_state_manager.py).
    static constexpr int kActionCodeIdle = 0;

    /// What each channel's last tag reading states, unset for no tag. file_head_firmware_locked()
    /// lays the head's record over it.
    std::array<std::optional<helix::ams::Observation>, kNumTools> tag_firmware_{};

    /// Files the tag's reading with the record's type and color over it, or drops the source when
    /// neither states anything.
    void file_head_firmware_locked(int head);

    /// The reader last showed a real card: a CARD_UID with a nonzero byte.
    std::array<std::optional<bool>, kNumTools> tag_has_card_{};

    /// SpoolLink is installed. Everything below stays unused without it.
    bool spoollink_ = false;

    /// 0 for none. The firmware drops it on every load of a head with no card, so 0 never unlinks
    /// a lane.
    std::array<std::optional<int>, kNumTools> task_spool_id_{};
    /// The order the ids last changed in: of two heads naming one spool, the later holds it.
    std::array<uint32_t, kNumTools> spool_id_change_{};
    uint32_t spool_id_changes_ = 0;

    /// A link or unlink not stated back yet: until it is, or the deadline passes, the id the
    /// firmware states predates the edit.
    struct SpoolEdit {
        int wanted = 0;
        std::chrono::steady_clock::time_point deadline;
    };
    std::array<std::optional<SpoolEdit>, kNumTools> spool_edit_{};

    /// The card seated on each head, empty for none.
    std::array<std::string, kNumTools> card_uid_{};
    /// The spool each seated card is tied to, 0 for not known.
    std::array<int, kNumTools> card_spool_{};
    /// The card a head held when a spool was linked past it, empty for nothing to ask.
    std::array<std::string, kNumTools> card_linked_past_{};

    /// SET_SPOOL_ID would tie no card that is not tied already: no card, or the spool's own.
    [[nodiscard]] bool link_leaves_card_alone_locked(int head, int spool_id) const;
    /// The write that links @p info's spool without SpoolLink. Nullopt when the id alone will do.
    [[nodiscard]] std::optional<RecordWrite> plan_link_past_card_locked(int head,
                                                                        const SlotInfo& info) const;
    [[nodiscard]] bool spool_edit_out_locked(int head) const;
    /// The spool @p head's lane record is linked to, 0 for none.
    [[nodiscard]] int record_spool_locked(int head) const;
    /// The one head that holds @p spool_id by the firmware's word, -1 for none.
    [[nodiscard]] int firmware_spool_head_locked(int spool_id) const;
    /// Takes a spool off a head's record when the firmware names it on another head.
    void release_moved_spools_locked(FrameEffects& fx);

    /// Whether a write to @p head's record needs FORCE=1: it is official with no card behind it,
    /// or SpoolLink holds a spool for it. Nullopt for no write at all: a real tag's record, or an
    /// official flag with no card reading yet.
    [[nodiscard]] std::optional<bool> record_write_needs_force_locked(int head) const;

    /// The lines of the record a user edit changes, both with FORCE=1 on an official head with no
    /// card. Nullopt when nothing goes out: the record agrees (every line resets the head's flow
    /// calibration), a real tag owns it, the material cannot be sent, or the record is unread and
    /// the user declared none (@p material_declared).
    [[nodiscard]] std::optional<RecordWrite>
    plan_record_write_locked(int head, const SlotInfo& info, bool material_declared) const;

    /// The sub-type the head keeps when @p info names no product line for the same filament.
    [[nodiscard]] std::string kept_subtype_locked(int head, const SlotInfo& info) const;

    /// What storing one edit on a head takes. One command goes out, if any.
    struct HeadEdit {
        std::optional<RecordWrite> record;
        std::string command;
        bool past_card = false;     ///< links the head and leaves its card's own spool alone
        bool resets_flow = false;   ///< the command resets the head's flow calibration
        bool moves_spool = false;   ///< the lane gets or loses its spool
        bool spool_changes = false; ///< the firmware has a new spool id to echo
        bool writes_record = false; ///< the firmware has a new type or color to echo
    };
    [[nodiscard]] HeadEdit plan_head_edit_locked(int head, const SlotInfo& before,
                                                 const SlotInfo& edited) const;

    /// Whether a user edit may not write @p head's record: the offset calibration holds the heads,
    /// a print is running or its state is unread, or it is paused while the record still names a
    /// type (one the firmware cleared is the runout reload, which the resume writes anyway).
    [[nodiscard]] bool record_writes_held_locked(int head) const;

    /// FORCE=1 rewrites for heads flagged official with no card behind them, whose record holds
    /// exactly what this backend's stored edit says. A filament_detect/set write (Extended
    /// Firmware) leaves that flag, and the firmware then refuses plain writes, the stock screen's
    /// included. Empty until print_stats.state reads neither printing nor paused. Marks each head
    /// sent.
    [[nodiscard]] std::vector<std::pair<int, std::string>> official_flag_repairs_locked();

    /// The offset calibration parks, heats and probes the heads between its steps.
    [[nodiscard]] bool calibration_holds_heads_locked() const;

    /// print_stats.state is known, neither printing nor paused, and no calibration runs.
    [[nodiscard]] bool heads_free_locked() const;

    /// The firmware forgets a head's record when filament leaves its toolhead, though the spool
    /// still sits in the feeder. One script per head whose record names no type while its lane
    /// declares a material for the spool that is still there, no read is pending, no feed is
    /// moving it, and the heads are free. Marks each head sent until its record names a type.
    [[nodiscard]] std::vector<std::pair<int, std::string>> record_restores_locked();

    /// Empty unless the record is known to name no type, may be written, and the slot names a
    /// material. States the head's unechoed edit, else the lane record.
    [[nodiscard]] std::string unset_record_restore_locked(int head) const;

    /// Sends each script as its own request. Main thread, without mutex_.
    void dispatch_record_scripts(const std::vector<std::pair<int, std::string>>& writes,
                                 const char* why);

    /// One script per head the paused task uses whose record names no type, which the firmware's
    /// RESUME gate checks: extruders_used, the heads the map routes to, and @p active_slot.
    [[nodiscard]] std::vector<std::pair<int, std::string>>
    resume_record_repairs_locked(int active_slot) const;

    /// Sends each repair in order, then runs @p next on the main thread whatever they answered: a
    /// refused head leaves RESUME to report the firmware's own refusal.
    void send_resume_repairs_then(std::vector<std::pair<int, std::string>> repairs,
                                  std::function<void()> next);

    /// Refeeds @p slot and reports success only when the feeder then confirms the load. FEED_AUTO
    /// answers OK without feeding when the port reads empty under PRINTING=1, so its answer proves
    /// nothing.
    void run_runout_refeed(int slot, ResumeReadyCallback on_ready);

    /// The success test FEED_AUTO applies before it raises 525.
    [[nodiscard]] static bool load_confirmed(const ChannelSnapshot& snap) {
        return snap.state == "load_finish" && snap.error == "ok";
    }

    /// "no_filament" is any empty feeder, and ""/"none" a channel with nothing to say.
    [[nodiscard]] static bool channel_error_is_fault(const std::string& error) {
        return error != "ok" && !error.empty() && error != "none" && error != "no_filament";
    }

    /// A load, or a hand feed, finished with no error.
    [[nodiscard]] static bool feeder_reports_loaded(const ChannelSnapshot& snap) {
        return load_confirmed(snap) || (snap.state == "manual_sta_finish" && snap.error == "ok");
    }

    /// A *_fail state, or a channel_error that is a fault.
    [[nodiscard]] static bool feed_failure_reported(const ChannelSnapshot& snap) {
        return snapmaker::classify_channel_state(snap.state).is_fail ||
               channel_error_is_fault(snap.error);
    }

    /// An automatic feeder serves this head, so its channel_state speaks for the nozzle.
    [[nodiscard]] static bool feeder_serves_head(const ChannelSnapshot& snap) {
        return snap.module_exist && !snap.disable_auto && !snap.state.empty();
    }

    /// Judges a refeed now when the feeder reads load_finish, else on the head's next settled
    /// frame or at kRefeedFrameWait. Main thread.
    void await_refeed_outcome(int slot, ResumeReadyCallback on_ready);
    void finish_refeed_wait();
    void settle_refeed(int slot, ResumeReadyCallback on_ready);

    /// The head whose unconfirmed load holds Resume: @p preferred when it is one, else the lowest
    /// the print uses, else -1.
    [[nodiscard]] int unconfirmed_load_head_locked(int preferred) const;

    /// Resume refused over @p head's unconfirmed load; the detail offers Resume as the retry only
    /// when @p retry_on_resume.
    [[nodiscard]] AmsError unconfirmed_load_error(int head, std::string technical,
                                                  bool retry_on_resume = true) const;

    /// A nozzle change is out on this head: its rows stay disabled until the answer.
    std::array<bool, snapmaker::kToolCount> nozzle_change_in_flight_{};

    void finish_nozzle_change(int head);

    /// Main thread: hands @p error to @p on_done or shows it, then re-announces the state so that
    /// the row redraws from what the head reports.
    void nozzle_change_failed(const AmsError& error, const DeviceActionDone& on_done);

    /// A print that ends forgets the unconfirmed loads and the used-heads check.
    void apply_print_state_locked(const std::string& state);

    /// True once per print, on its first printing frame that names its state or file (only its
    /// file after a restart that never left the print).
    [[nodiscard]] bool used_heads_check_due_locked(bool frame_names_state, bool frame_names_file);

    /// By the task's map when one is configured, else the default routing.
    [[nodiscard]] std::set<int> heads_for_tools_locked(const std::set<int>& tools) const;

    /// Warns about each head the file prints from that its feeder reports not loaded and the
    /// firmware will not load itself (not in extruders_used). Silent when the tools cannot be
    /// read.
    void warn_unloaded_used_heads(const std::string& filename, uint32_t print);

    /// Drops what a tag that is gone stated, falling back to the head's record. Returns whether
    /// there was anything to drop.
    bool retract_tag_reading_locked(int slot_index, SlotInfo& slot);

    /// Last filament_feed frame's raw per-channel fields (channel_state,
    /// channel_error, filament_detected, module_exist, disable_auto), written
    /// by handle_status before classification. Each write replaces the
    /// whole entry, defaulting any feeder field that frame omitted;
    /// sensor_enabled arrives from the motion-sensor objects instead and is
    /// carried across a feeder write. Read by channel_snapshot().
    std::array<ChannelSnapshot, kNumTools> channel_snapshots_{};
    /// The heads the last operation of ours feeds, each until its channel says it is over.
    std::array<bool, kNumTools> feed_asked_{};

    /// The last in-progress channel_state was a preload_*, which preload_finish ends; any other op
    /// only rests there.
    std::array<bool, kNumTools> preload_in_flight_{};

    /// The last in-progress channel_state was an unload_*, for
    /// preload_finish_ends_unload_locked().
    std::array<bool, kNumTools> unload_in_flight_{};

  protected:
    /// The insert rule (#1710): a tag reading that changes is judged by classify_insert(), and
    /// only a different spool clears the lane's record. The first reading of a lane is its
    /// baseline. Runs before the lane is painted, so the clear is not masked by the old
    /// declaration.
    void check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                    const helix::ams::SpoolEvidence& observed);

    /// A load on @p head ended unconfirmed. Only during a print: outside one there is no Resume to
    /// hold.
    void mark_load_unconfirmed_locked(int head, std::string_view why);

    /// Whether Resume may refeed @p head itself. False refuses Resume and leaves the load to the
    /// user.
    [[nodiscard]] virtual bool resume_may_refeed_locked(int head) const {
        (void)head;
        return true;
    }

    /// The user, not a feeder, puts filament into @p head.
    [[nodiscard]] bool loads_by_hand_locked(int head) const {
        return hand_fed_head_[head] ||
               (resume_may_refeed_locked(head) && feeder_absent(channel_snapshots_[head]));
    }

  private:
    /// The firmware states brand, total weight and translucency. No tag states a color name.
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.brand = true, .translucency = true, .total_weight = true};
    }

    /// The firmware ships AUTO_FEEDING_BATCH.
    bool use_batch_macro_ = false;

    /// The batch macro's status object, in the config's own case, "" without the macro.
    std::string batch_macro_object_;

    /// The firmware ships the toolhead offset calibration.
    bool nozzle_offset_supported_ = false;

    /// The status object of the macro that maps heads to feeder channels, "" without it.
    std::string feed_variable_object_;

    /// The stock wiring until that macro states its own.
    snapmaker::feed_mode::FeedChannelMap feed_channels_ = snapmaker::feed_mode::stock_channel_map();

    // Auto loading (src/printer/ams_backend_snapmaker_auto_load.cpp).
    /// Some head's feeder has reported its mode, so the rows have a state to show.
    [[nodiscard]] bool auto_load_reported() const;
    void append_auto_load_actions(std::vector<helix::printer::DeviceAction>& out) const;
    /// Empty when @p value is not a bool or the head names no feeder channel.
    [[nodiscard]] std::string auto_load_gcode(size_t head, const std::any& value) const;
    void update_feed_channels_locked(const nlohmann::json& status);

    /// The batch the running job sent, verified head by head from channel_state.
    BatchPlan batch_;

    // Each lane's last tag reading.
    helix::ams::SlotFingerprintTracker rfid_tracker_;
};

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
