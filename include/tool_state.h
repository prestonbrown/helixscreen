// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "axis.h"
#include "core/observer_guard.h" // SubjectLifetime
#include "core/subject.h"
#include "json_fwd.h"
#include "subject_managed_panel.h"
#include "tool_offsets.h"

#include <array>
#include <functional>
#include <lvgl.h>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;
class IMoonrakerClient;

// Forward declaration
class PrinterDiscovery;

enum class DetectState {
    PRESENT = 0,
    ABSENT = 1,
    UNAVAILABLE = 2,
};

/// One axis of a tool's own offset (helix::tool_offsets), with the bookkeeping
/// the save path needs. The rules are the same on every axis, which is why
/// this is one record rather than three sets of fields.
struct ToolAxisOffset {
    float mm = 0.0f;
    /// Whether a value has ever been reported for this axis. 0.000 is a
    /// legitimate offset, so the value alone cannot say "not known yet".
    bool known = false;
    /// The offset as last persisted (or as first seen, which is the config
    /// value on a fresh connect). `mm` differing from this is what makes the
    /// axis dirty — a runtime SET_TOOL_PARAMETER is lost on the next Klipper
    /// restart unless it is saved.
    float saved_mm = 0.0f;

    [[nodiscard]] bool dirty() const {
        return known && mm != saved_mm;
    }
};

struct ToolInfo {
    int index = 0;
    std::string name = "T0"; ///< G-code identity, 0-based ("T0"). What a user types.
    /// Physical label, 1-based ("Tool 1"). What is on the machine. Empty for a
    /// lane where tools are lanes: label its head through head_identity().
    std::string display_label;
    /// The nozzle this tool prints through, by the name its temperature is kept under:
    /// its extruder, or its own heater where tools share one (helix::tool_heaters).
    std::optional<std::string> extruder_name = "extruder";
    std::optional<std::string> heater_name;
    /// The Klipper extruder this tool shares with others (helix::tool_heaters); nullopt
    /// where the nozzle's own extruder pushes its filament. Read it through motor().
    std::optional<std::string> shared_motor;
    std::optional<std::string> fan_name;
    /// The tool's own X/Y/Z offsets, indexed by axis_index(). Read and written
    /// only through helix::tool_offsets — which store is authoritative is a
    /// per-firmware question that module owns.
    std::array<ToolAxisOffset, 3> gcode_offsets{};

    [[nodiscard]] ToolAxisOffset& gcode_offset(Axis axis) {
        return gcode_offsets[static_cast<size_t>(axis_index(axis))];
    }
    [[nodiscard]] const ToolAxisOffset& gcode_offset(Axis axis) const {
        return gcode_offsets[static_cast<size_t>(axis_index(axis))];
    }

    bool active = false;
    bool mounted = false;
    DetectState detect_state = DetectState::UNAVAILABLE;
    int backend_index = -1; ///< 0 when the filament system feeds this tool, -1 for direct drive
    int backend_slot = -1;  ///< Fixed slot in that backend (-1 = any/dynamic)
    /// This tool's lane is the one seated in its head, whether that head is
    /// mounted or parked. Where a hub feeds several lanes into one head, it
    /// says which of them the head holds.
    bool lane_seated = false;

    [[nodiscard]] std::string effective_heater() const {
        if (heater_name)
            return *heater_name;
        if (extruder_name)
            return *extruder_name;
        return "extruder";
    }

    /// The Klipper extruder that pushes filament for this tool: what a command that
    /// takes EXTRUDER= names. Equal to extruder_name unless tools share a motor.
    [[nodiscard]] const std::optional<std::string>& motor() const {
        return shared_motor ? shared_motor : extruder_name;
    }
};

/// One printing end the carriage can hold. Several tools share a head where
/// filament lanes feed one extruder through a hub, so a printer can publish
/// more tools than it has heads.
struct PhysicalHead {
    /// The extruder this head heats, or nullopt where its tool names none.
    std::optional<std::string> extruder_name;
    /// Every tool that prints through this head, ascending. Never empty.
    std::vector<int> tool_indices;
    /// The tool whose lane is seated in this head, or -1 where none is, or
    /// where more than one claims it and so none can be believed.
    int seated_tool = -1;

    [[nodiscard]] bool holds_tool(int tool_index) const;
    /// The tool that stands for this head: @p active_tool when it prints
    /// through this head, else the tool whose lane is seated in it, else the
    /// head's lowest tool. Selecting the head sends this tool, so mounting a
    /// head that is already mounted changes nothing, and mounting a parked one
    /// keeps the lane it holds instead of swapping filament on the way.
    [[nodiscard]] int representative_tool(int active_tool) const;
};

/// The physical heads behind @p tools, in the order they stand on the machine:
/// by each head's lowest tool where every tool is a head, and by extruder
/// ("extruder", "extruder1", ...) with @p tools_are_lanes, since lane numbers
/// follow a lane map rather than the heads.
/// Tools naming the same extruder share one head; a tool naming none is a head
/// of its own, since nothing says it shares one. With @p heads_share_heater
/// every tool is a head of its own even where several name one extruder: they
/// are separate nozzles driven and heated through it in turn.
[[nodiscard]] std::vector<PhysicalHead> physical_heads(const std::vector<ToolInfo>& tools,
                                                       bool heads_share_heater = false,
                                                       bool tools_are_lanes = false);

/// The index into @p heads of the head @p tool_index prints through, or -1.
[[nodiscard]] int head_index_for_tool(const std::vector<PhysicalHead>& heads, int tool_index);

/// Who a head is, for every surface that labels one: helix::head_identity()
/// decides it and the helix::ui head_*_label() functions spell it, so no
/// surface turns a tool or an extruder into a head's label on its own.
struct HeadIdentity {
    /// The head's G-code name, spelled like ToolInfo::name ("T1", "Left").
    /// Empty where tool numbers name lanes: no G-code name selects the head
    /// there, so it goes by its extruder ("E0", or its number).
    std::string name;
    /// The 0-based number the head is labeled by (its extruder's number where
    /// the name is empty); -1 for no head.
    int index = -1;
    /// The G-code name of the tool the head stands for ("T7"), where tools are
    /// lanes that several share a head; empty where the head is its own tool.
    std::string lane_code;
};

/// Head @p head_index of @p heads (physical_heads() over @p tools) as a label
/// names it. Where every tool is a head, the head is its representative tool,
/// named and numbered as that tool. With @p tools_are_lanes T<n> loads the
/// lane mapped T<n>, wherever it feeds, so no T number names a head, not even
/// a klipper-toolchanger tool's: the head has no name, is numbered by its
/// extruder ("extruder3" is 3; its place in @p heads where its extruder is
/// not numbered), and the lane it stands for is lane_code.
[[nodiscard]] HeadIdentity head_identity(const std::vector<ToolInfo>& tools,
                                         const std::vector<PhysicalHead>& heads, int head_index,
                                         int active_tool, bool tools_are_lanes);

/// Tool topology sourced from an AMS backend: multiplexing systems (e.g. AFC)
/// and tool changers both push it. When set, ToolState rebuilds its tool list
/// from this and ignores extruder enumeration. tool_to_slot[i] is the backend
/// slot index that tool i sources.
struct ToolTopology {
    int tool_count = 0;
    int active_tool = -1;
    /// The carriage can hold no tool at all, so active_tool -1 is a real state
    /// rather than "nothing loaded". True where selecting a slot mounts a tool.
    bool allows_empty_carriage = false;
    std::vector<int> tool_to_slot;
    /// The extruder each tool's slot feeds, indexed like tool_to_slot. Empty
    /// where the backend does not say, which leaves the tool the extruder it
    /// already had.
    std::vector<std::string> tool_extruder;
    /// Whether each tool's lane is the one seated in its head, mounted or
    /// parked, indexed like tool_to_slot. Empty where the backend does not
    /// say, which leaves no lane seated.
    std::vector<bool> tool_seated;
    /// The G-code number each tool's head owns, indexed like tool_to_slot, -1
    /// where unknown. Filled only where tools are heads: a head's number does
    /// not follow its position when numbers skip (T0, T2). Empty where the
    /// backend does not say, which names tool i by its position.
    std::vector<int> tool_numbers;
    /// Every tool is its own nozzle, all driven and heated through one extruder
    /// (AmsBackend::heads_share_heater()).
    bool heads_share_heater = false;
    /// Tool numbers name lanes, not heads (AmsBackend::tool_numbers_name_lanes()).
    bool tools_are_lanes = false;
};

/// Manages tool information for multi-tool printers (toolchangers, multi-extruder).
/// Thread safety: All public methods must be called from the LVGL/UI thread only.
/// Subject updates are routed through helix::ui::queue_update() from background threads.
class ToolState {
  public:
    static ToolState& instance();
    ToolState(const ToolState&) = delete;
    ToolState& operator=(const ToolState&) = delete;

    void init_subjects(bool register_xml = true);
    void deinit_subjects();
    [[nodiscard]] bool subjects_initialized() const {
        return subjects_initialized_;
    }

    void init_tools(const helix::PrinterDiscovery& hardware);

    /// Re-render every tool's translated display label ("Tool 2") in the
    /// current language and bump tools_version so consumers redraw.
    void refresh_display_labels();
    void update_from_status(const nlohmann::json& status);

    /// Push AMS-backend-derived topology. Overrides extruder-based init. Idempotent:
    /// rebuilds tools_ only when count or mapping changes; updates active_tool_index_
    /// every call. Must be called from the LVGL/UI thread.
    void set_ams_topology(const ToolTopology& topo);

    /// Remove the AMS topology override. tools_ is cleared; caller should follow
    /// with init_tools() to repopulate from extruders/toolchanger if appropriate.
    void clear_ams_topology();

    [[nodiscard]] bool ams_topology_active() const {
        return ams_topology_active_;
    }

    /// A backend whose carriage can be empty and which owns no tool table
    /// decides which head is mounted; -1 is an empty carriage. While set,
    /// update_from_status() no longer derives the active tool from
    /// toolhead.extruder or toolchanger.tool_number, which name the last head
    /// used rather than a mounted one. An index naming no listed tool reads as
    /// an empty carriage. Must be called from the LVGL/UI thread.
    void set_backend_active_tool(int index);

    /// Hand the active tool back to the status frame. A no-op when no backend
    /// owns it. Must be called from the LVGL/UI thread.
    void clear_backend_active_tool();

    [[nodiscard]] bool backend_owns_active_tool() const {
        return backend_owns_active_tool_;
    }

    [[nodiscard]] const std::vector<ToolInfo>& tools() const {
        return tools_;
    }
    [[nodiscard]] const ToolInfo* active_tool() const;
    /// The part fan named by the tool that prints through @p extruder, as the tool
    /// reports it ("T1_part_fan" or a full object name). Empty unless the tools
    /// carry part fans of their own, which takes two tools naming different fans.
    [[nodiscard]] std::string own_part_fan_for_extruder(const std::string& extruder) const;
    [[nodiscard]] int active_tool_index() const {
        return active_tool_index_;
    }
    [[nodiscard]] int tool_count() const {
        return static_cast<int>(tools_.size());
    }
    [[nodiscard]] bool is_multi_tool() const {
        return tools_.size() > 1;
    }

    /// Number of distinct physical extruders backing the current tool list.
    ///
    /// NOT interchangeable with tool_count(): set_ams_topology() expands tools_
    /// to one entry per filament SLOT, so a 4-slot AMS on a single-hotend
    /// printer reports 4 tools and 1 extruder. Only tools carrying an extruder
    /// name count, and duplicates collapse — the AMS rebuild leaves slots past
    /// the real extruder list with no mapping at all.
    [[nodiscard]] int extruder_count() const;

    /// Whether the printer physically has more than one hotend/extruder.
    ///
    /// The predicate for anything annotating a single nozzle with which tool it
    /// is (the nozzle_icon tool badge). is_multi_tool() is the wrong test there:
    /// it counts AMS slots fed into one hotend, which need no badge.
    [[nodiscard]] bool has_multiple_extruders() const {
        return extruder_count() > 1;
    }

    /// The printing ends behind the tool list (helix::physical_heads()). What
    /// a surface that draws one control per head counts, where tool_count()
    /// would draw one per filament lane on a hub-fed rig. Built once per tool
    /// list: the reference stays valid until the list next changes.
    [[nodiscard]] const std::vector<PhysicalHead>& physical_heads() const;

    /// The physical heads that name an extruder, in physical_heads() order:
    /// the ones a heater target can be aimed at. Heads sharing one heater
    /// count once, through the head that reads it (head_reads_heater()), or
    /// their lowest while none is mounted.
    [[nodiscard]] std::vector<PhysicalHead> heated_heads() const;

    /// helix::head_identity() of @p head, one of physical_heads() or
    /// heated_heads(), against the current tools and active tool.
    [[nodiscard]] HeadIdentity head_identity(const PhysicalHead& head) const;
    /// head_identity() of the head @p tool_index prints through, or of the
    /// head heating @p extruder_name (the first, where heads share a heater).
    /// Where every tool is a head that is the tool itself, by name and index.
    /// Index -1 for no such head.
    [[nodiscard]] HeadIdentity head_identity_for_tool(int tool_index) const;
    [[nodiscard]] HeadIdentity head_identity_for_extruder(const std::string& extruder_name) const;

    /// Whether head @p head_index (into physical_heads()) shows its extruder's
    /// temperature as its own: it names an extruder, and either its heater is
    /// its own or it is the mounted head of a shared one. A docked nozzle on a
    /// shared heater is cold whatever the heater reads.
    [[nodiscard]] bool head_reads_heater(int head_index) const;

    /// Whether the printer has several physical toolheads: a tool changer or
    /// more than one hotend. AMS slots feeding one hotend do not count.
    [[nodiscard]] bool has_multiple_toolheads() const {
        return physical_heads().size() > 1;
    }

    /// Returns "Nozzle" for single-tool, "Nozzle 1" for multi-tool (active tool),
    /// or the tool's configured Klipper name ("Nozzle Left") when it has one.
    [[nodiscard]] std::string nozzle_label() const;
    /// nozzle_label() for @p tool_index's nozzle rather than the mounted one.
    [[nodiscard]] std::string nozzle_label(int tool_index) const;

    /// Whether a nozzle readout must say which nozzle it means: several
    /// extruders, or several nozzles taking turns on one shared heater. False
    /// for lanes feeding one hotend, where the loaded lane names no nozzle.
    [[nodiscard]] bool names_mounted_nozzle() const;

    /// The tools are separate nozzles sharing one extruder and heater.
    [[nodiscard]] bool heads_share_heater() const {
        return ams_topology_active_ && heads_share_heater_;
    }

    /// The tools are lanes a filament system maps, not heads.
    [[nodiscard]] bool tools_are_lanes() const {
        return ams_topology_active_ && tools_are_lanes_;
    }

    /// Whether a macro parameter that picks a tool picks one of several heads. False
    /// where the tools are lanes: `T<n>` loads a lane there, while the tool changer
    /// under it numbers heads, so nothing says which of the two a macro's `T` means.
    [[nodiscard]] bool tool_numbers_pick_heads() const {
        return has_multiple_toolheads() && !tools_are_lanes();
    }

    /// The number that picks the head @p tool_index is in a macro parameter: the one
    /// `T<n>` mounts it by now, or its position where the printer numbers no tool.
    /// nullopt where there is nothing to pick or no sure answer: one toolhead, tools
    /// that are lanes, no such tool (an empty carriage), or a tool left without a number
    /// beside others that have one.
    [[nodiscard]] std::optional<int> gcode_tool_number(int tool_index) const;

    /// Request a tool change, delegating to AMS backend or falling back to Tn gcode.
    /// Callbacks are invoked asynchronously from the API response.
    void request_tool_change(int tool_index, IMoonrakerAPI* api,
                             std::function<void()> on_success = nullptr,
                             std::function<void(const std::string&)> on_error = nullptr);

    /// Returns tool name (e.g. "T0") for the given extruder name, or empty if not found.
    /// Where the tools share one heater it is the mounted tool's, empty with none mounted.
    [[nodiscard]] std::string tool_name_for_extruder(const std::string& extruder_name) const;

    /// Returns the extruder name (e.g. "extruder1") tool @p tool_index heats, or
    /// empty when there is no such tool or it names no extruder.
    [[nodiscard]] std::string extruder_name_for_tool(int tool_index) const;

    /// The number of the head that holds @p nozzle (a ToolInfo::extruder_name), which
    /// selects the head and indexes its nozzle size and flow cap: N for "extruderN", the
    /// tool's index for a nozzle known by its own heater. 0 for any name on a printer
    /// with one nozzle. nullopt where no tool holds it: never stand in another head.
    [[nodiscard]] std::optional<int> head_number_for_nozzle(const std::string& nozzle) const;

    /// tool_heaters::Layout::min_extrude_c of the connected printer.
    [[nodiscard]] int min_extrude_floor_c() const {
        return min_extrude_floor_c_;
    }

    /// ToolInfo::motor() of the tool that holds @p nozzle, else @p nozzle itself.
    [[nodiscard]] std::string motor_for_nozzle(const std::string& nozzle) const;

    /// Returns the tool's physical label (e.g. "Tool 1") for the given extruder
    /// name, or empty if not found. Where the tools share one heater it is the
    /// mounted tool's, empty with none mounted.
    [[nodiscard]] std::string display_label_for_extruder(const std::string& extruder_name) const;

    lv_subject_t* get_active_tool_subject() {
        return &active_tool_;
    }

    /**
     * @brief Death signal for the subjects this singleton owns.
     *
     * Long-lived observers outside ToolState — PrintStatusPanel watches
     * get_active_tool_subject() to re-render the nozzle temperature label — must
     * pass this to observe_*(). deinit_subjects() frees every observer node on
     * these subjects, and several tests call it mid-process, so a guard without
     * the token dereferences a freed observer on its next reset().
     */
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }
    lv_subject_t* get_tool_count_subject() {
        return &tool_count_;
    }
    lv_subject_t* get_tools_version_subject() {
        return &tools_version_;
    }
    lv_subject_t* get_tool_badge_text_subject() {
        return &tool_badge_text_;
    }
    lv_subject_t* get_show_tool_badge_subject() {
        return &show_tool_badge_;
    }
    /// names_mounted_nozzle() as a subject (1/0), written beside the badge: the
    /// printers where a tool number appears at all.
    lv_subject_t* get_names_mounted_nozzle_subject() {
        return &names_mounted_nozzle_;
    }
    /// extruder_count() as a subject, published as "extruder_count": refreshed
    /// whenever the head list is invalidated, so a control shown only on a
    /// multi-nozzle printer follows the hardware rather than its attach-time value.
    lv_subject_t* get_extruder_count_subject() {
        return &extruder_count_;
    }

    /// The most heads the narrow tool strip of the default home layouts draws a
    /// touch-sized segment for.
    static constexpr int kNarrowStripHeads = 4;
    /// 1 while there are more physical heads than kNarrowStripHeads, published as
    /// "tool_heads_many" and refreshed with the head list. The default home
    /// layouts key their wide tool strip on it (assets/config/default_layout.json).
    lv_subject_t* get_tool_heads_many_subject() {
        return &tool_heads_many_;
    }

    // Per-tool offsets (helix::tool_offsets)
    //
    // Registered for XML as the per_tool_{x,y,z}_supported trio plus the
    // any_tool_offset_dirty aggregate. The per-tool values themselves live in
    // tools_ and are read through the tool_offset_*() accessors below. A
    // firmware that keeps only Z leaves the X and Y supported members at 0
    // forever.

    /// Whether this printer keeps @p axis's offset per toolhead (1) or not (0).
    /// Gates whether a UI may offer controls for that axis at all.
    lv_subject_t* get_per_tool_axis_supported_subject(Axis axis) {
        return axis_member(axis, per_tool_x_supported_, per_tool_y_supported_,
                           per_tool_z_supported_);
    }
    /// 1 when any tool's offset on ANY axis differs from what is persisted.
    /// What a save affordance that covers all three axes binds to.
    lv_subject_t* get_any_tool_offset_dirty_subject() {
        return &any_tool_offset_dirty_;
    }

    /// One-shot query for the per-tool offsets after init_tools().
    ///
    /// The subscription alone is not enough: Moonraker sends the tool objects
    /// once in the initial snapshot, which arrives BEFORE tools_ exists (so
    /// update_from_status() drops it), and thereafter republishes only what
    /// CHANGED. Without this the selector would sit at "no value reported"
    /// until someone happened to move an offset.
    void query_tool_offsets(IMoonrakerClient* client, const helix::PrinterDiscovery& hardware,
                            std::function<void()> on_applied = {});

    /// The tool whose offsets @p tool_index prints with: itself where every
    /// tool is a head, else the printer's own tool on the head its lane feeds
    /// (lane T0 in extruder2 takes tool T2's). -1 for none. The offset
    /// accessors below take this index; the save and set G-code number it.
    [[nodiscard]] int offset_tool_for(int tool_index) const;

    /// head_identity() of the head printer tool @p offset_tool (an
    /// offset_tool_for() index) sits on. Index -1 for none.
    [[nodiscard]] HeadIdentity head_identity_for_offset_tool(int offset_tool) const;

    /// Tools with at least one axis whose offset differs from what is
    /// persisted, lowest index first. Empty when nothing needs saving. Ask
    /// tool_offset_dirty() which axes.
    [[nodiscard]] std::vector<int> dirty_tool_indices() const;

    /// Whether @p tool_index's @p axis offset differs from what is persisted.
    /// False when the index is out of range or nothing has been reported.
    [[nodiscard]] bool tool_offset_dirty(int tool_index, Axis axis) const;

    /// A tool's current @p axis offset in mm, or 0 when the index is out of
    /// range or nothing has been reported for it.
    [[nodiscard]] float tool_offset_mm(int tool_index, Axis axis) const;

    /// Whether a value has ever been reported for @p tool_index's @p axis.
    /// What lets a UI tell a tool sitting at 0.000 from one it knows nothing
    /// about.
    [[nodiscard]] bool tool_offset_known(int tool_index, Axis axis) const;

    /// Apply a locally-issued offset change for @p tool_index's @p axis, in
    /// microns.
    ///
    /// The UI writes the value here rather than poking the published subject,
    /// so tools_ — the sole input to dirty_tool_indices() and
    /// tool_offset_mm() — stays the single source of truth. Poking the subject
    /// alone left the tool invisible to the save path until the firmware
    /// echoed back, so a save in that window silently discarded it.
    void set_tool_offset_local(int tool_index, Axis axis, int microns);

    /// Record that every axis of tool @p tool_index is now persisted as it
    /// stands. Per tool rather than per axis because a save flushes every
    /// dirty axis of a tool in the same SAVE_CONFIG — a Z-only save would
    /// restart Klipper and silently drop an unsaved X. Call after the save
    /// gcode has been accepted, not before — an optimistic clear would hide a
    /// save that failed.
    void mark_tool_offsets_saved(int tool_index);

    /// Remembers every tool's offsets as they are now, for settle_run_offsets().
    void snapshot_offsets_for_run();

    /**
     * @brief Marks saved the offsets a self-saving firmware run changed.
     *
     * A run's last offset can still be on its way in a status frame when the run's
     * rpc answers, so this re-reads every tool's offsets first and marks saved, once
     * they have landed, exactly the tools that differ from snapshot_offsets_for_run().
     * An unsaved hand edit on another tool stays dirty.
     */
    void settle_run_offsets(IMoonrakerClient* client, const helix::PrinterDiscovery& hardware);

  private:
    /// The X, Y or Z member of a subject trio.
    static lv_subject_t* axis_member(Axis axis, helix::Subject& x, helix::Subject& y,
                                     helix::Subject& z) {
        lv_subject_t* members[] = {&x, &y, &z};
        return members[axis_index(axis)];
    }

    /// Whether init_tools() found a per-tool offset on any axis.
    [[nodiscard]] bool per_tool_offsets_supported() const;

    /// Whether status frames update tools_' offsets on @p axis: an axis the UI
    /// may edit, or one the firmware's own calibration stages for SAVE_CONFIG
    /// (tool_offsets::firmware_stages_axis), which Save must see without an
    /// edit control HelixScreen cannot send.
    [[nodiscard]] bool follows_axis(Axis axis) const;
    [[nodiscard]] bool follows_any_axis() const;

    /// mark_tool_offsets_saved() for each tool whose offsets differ from the snapshot.
    void mark_changed_since_snapshot_saved();

    /// Offsets at snapshot_offsets_for_run(), indexed like object_tools().
    std::vector<std::array<float, 3>> run_offset_baseline_;

    /// Recompute any_tool_offset_dirty from tools_.
    void refresh_any_tool_dirty();
    /// Drop heads_cache_ after anything it derives from changed, and republish
    /// extruder_count_ and tool_heads_many_ from the rebuilt list.
    void invalidate_heads();

    ToolState() = default;

    SubjectManager subjects_;
    bool subjects_initialized_ = false;

    /// The offset model init_tools() resolved from the hardware, so the
    /// status path - which has no PrinterDiscovery - reads by direct lookup.
    helix::tool_offsets::OffsetReader offset_reader_;
    /// Per axis, tool_offsets::firmware_stages_axis() as init_tools() found it.
    std::array<bool, 3> firmware_staged_axes_{};

    /// Expires the tool-offset query callbacks, which fire from the WebSocket
    /// thread long after the request was issued. Declared after
    /// `subjects_` so reverse-order member destruction invalidates it before the
    /// subjects it protects; also invalidated by deinit_subjects() (#1165, #1146).
    helix::AsyncLifetimeGuard async_lifetime_;
    helix::Subject active_tool_{};
    helix::Subject tool_count_{};
    helix::Subject tools_version_{};

    // Tool badge subjects for nozzle_icon component (XML-bound).
    // Updated automatically by update_from_status() and init_tools().
    helix::Subject tool_badge_text_{};
    char tool_badge_text_buf_[16] = {};
    helix::Subject show_tool_badge_{};
    helix::Subject names_mounted_nozzle_{};
    helix::Subject extruder_count_{};
    helix::Subject tool_heads_many_{};

    // Per-tool offsets (helix::tool_offsets). Only a tool changer has any; on
    // every other printer the *_supported trio stays 0 and the aggregate is
    // never published. Individual members rather than arrays because
    // INIT_SUBJECT_INT derives the XML name from the member name.
    helix::Subject per_tool_x_supported_{};
    helix::Subject per_tool_y_supported_{};
    helix::Subject per_tool_z_supported_{};
    helix::Subject any_tool_offset_dirty_{};

    std::vector<ToolInfo> tools_;
    /// The tools init_tools() enumerated: the printer's own, one per head. The
    /// same as tools_ until a filament system's lanes replace that list; then
    /// `tool T<n>` status objects and per-tool offsets keep describing these.
    std::vector<ToolInfo> head_tools_;
    /// head_tools_ where tools are lanes, else tools_: what the printer's
    /// `tool T<n>` objects and per-tool offsets describe.
    std::vector<ToolInfo>& object_tools();
    const std::vector<ToolInfo>& object_tools() const;
    /// physical_heads() of tools_, built on first ask after the list changes.
    mutable std::optional<std::vector<PhysicalHead>> heads_cache_;
    /// The extruder heaters init_tools() found, sorted: the names a backend's
    /// per-tool extruder must be one of to be taken as a Klipper extruder.
    std::vector<std::string> discovered_extruders_;
    int active_tool_index_ = 0;

    // AMS topology override (set by AMS backends that multiplex tools, e.g. AFC).
    // When ams_topology_active_ is true, tools_ is sourced from the backend's
    // lane->tool mapping rather than from PrinterDiscovery extruder enumeration.
    bool ams_topology_active_ = false;
    int ams_topology_tool_count_ = 0;
    std::vector<int> ams_topology_tool_to_slot_;
    std::vector<std::string> ams_topology_tool_extruder_;
    std::vector<int> ams_topology_tool_numbers_;
    bool heads_share_heater_ = false;
    bool tools_are_lanes_ = false;

    // Set by set_backend_active_tool(): the backend, not the status frame,
    // says which head is mounted.
    bool backend_owns_active_tool_ = false;

    // klipper-toolchanger reports the mounted tool as toolchanger.tool_number,
    // -1 for an empty carriage, while toolhead.extruder keeps naming the last
    // extruder used. Set by init_tools() for a printer with a [toolchanger].
    int min_extrude_floor_c_ = 0; ///< See min_extrude_floor_c()
    bool toolchanger_reports_mount_ = false;

    // klipper-toolchanger's number for each tool, by index (-1: unnumbered).
    // Empty where Klipper gave no numbers; tool_number is then the position.
    std::vector<int> tool_numbers_;

    /// The tool index toolchanger.tool_number names, or -1 for none: an empty
    /// carriage, or a number no listed tool carries.
    [[nodiscard]] int index_for_tool_number(int number) const;
};

} // namespace helix
