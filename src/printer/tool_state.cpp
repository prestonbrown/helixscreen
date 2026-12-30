// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file tool_state.cpp
 * @brief ToolState singleton — models physical print heads (tools)
 *
 * Manages tool discovery from PrinterDiscovery and status updates
 * from Klipper's toolchanger / tool objects.
 */

#include "tool_state.h"

#include "ams_own_tool_numbers.h"
#include "ams_state.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/static_subject_registry.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "fixed_tool_topology.h"
#include "helix_fs.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "lvgl.h"
#include "printer_cache_registry.h"
#include "printer_discovery.h"
#include "sort_small.h"
#include "state/subject_macros.h"
#include "system/helix_paths.h"
#include "tool_heaters.h"
#include "tool_offsets.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace helix {

namespace hfs = helix::fs;

namespace {

/// Refuse a mutation that would publish into subjects that do not exist yet.
///
/// Every ToolState mutator ends in lv_subject_set_int(). Before
/// init_subjects() those subjects are still zeroed (LV_SUBJECT_TYPE_INVALID),
/// so LVGL drops each write and only warns, while the plain members the same
/// call rebuilt keep the new value. That divergence is invisible: tools_ says
/// four tools and tool_count says zero, and nothing republishes until some
/// unrelated path happens to rebuild the list. Applying nothing is the only
/// outcome that cannot diverge.
bool subjects_ready(bool initialized, const char* what) {
    if (initialized) {
        return true;
    }
    spdlog::error("[ToolState] {} before init_subjects() - ignored", what);
    return false;
}

/// "Tool 2" (or "T1"), in the active backend's noun and tool number style, for the
/// tool @p name at zero-based @p index.
std::string noun_tool_label(std::string_view name, int index) {
    return helix::ui::tool_name_label(helix::ui::active_tool_noun(),
                                      helix::ui::active_tool_number_style(), name, index);
}

} // namespace

ToolState& ToolState::instance() {
    static ToolState instance;
    return instance;
}

void ToolState::init_subjects(bool register_xml) {
    if (subjects_initialized_) {
        spdlog::debug("[ToolState] Subjects already initialized, skipping");
        return;
    }

    spdlog::trace("[ToolState] Initializing subjects (register_xml={})", register_xml);

    INIT_SUBJECT_INT(active_tool, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(tool_count, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(tools_version, 0, subjects_, register_xml);
    INIT_SUBJECT_STRING(tool_badge_text, "", subjects_, register_xml);
    INIT_SUBJECT_INT(show_tool_badge, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(names_mounted_nozzle, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(extruder_count, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(tool_heads_many, 0, subjects_, register_xml);

    // Per-tool offsets: which axes this printer keeps per toolhead, and the
    // aggregate save affordance. Defaults say "this printer has none and we
    // know nothing", which is the correct answer until init_tools() sees the
    // hardware and a status frame carries a value. The values themselves live
    // in tools_ and are read through the tool_offset_*() accessors.
    INIT_SUBJECT_INT(per_tool_x_supported, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(per_tool_y_supported, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(per_tool_z_supported, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(any_tool_offset_dirty, 0, subjects_, register_xml);

    subjects_initialized_ = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticSubjectRegistry::instance().register_deinit(
        "ToolState", []() { ToolState::instance().deinit_subjects(); });

    // A tool-offset query still in flight belongs to the previous printer:
    // applied now it would land on the next one's tools.
    helix::PrinterCacheRegistry::instance().register_invalidator(
        "ToolState", []() { ToolState::instance().async_lifetime_.invalidate(); });

    spdlog::trace("[ToolState] Subjects initialized successfully");
}

void ToolState::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    spdlog::debug("[ToolState] Deinitializing subjects");
    // Expire the in-flight query callbacks before the subjects they
    // ultimately notify go away (#1165, #1146).
    async_lifetime_.invalidate();

    tools_.clear();
    head_tools_.clear();
    min_extrude_floor_c_ = 0;
    heads_share_heater_ = false;
    tools_are_lanes_ = false;
    heads_cache_.reset();
    discovered_extruders_.clear();
    active_tool_index_ = 0;

    // Drop any AMS-backend override so the next init_subjects() / init_tools()
    // starts from a clean extruder-enumerated state. Without this, test fixtures
    // (and reconnect paths) inherit stale ams_topology_active_=true, which then
    // causes sync_from_backend() on a non-multiplexing backend to wipe tools_.
    ams_topology_active_ = false;
    backend_owns_active_tool_ = false;
    toolchanger_reports_mount_ = false;
    ams_topology_tool_count_ = 0;
    ams_topology_tool_to_slot_.clear();
    ams_topology_tool_extruder_.clear();
    ams_topology_tool_numbers_.clear();
    // The editable-axis subjects die below; the staged half of follows_axis()
    // must not outlive them into the next printer.
    firmware_staged_axes_ = {};

    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void ToolState::refresh_display_labels() {
    // A lane is no physical tool, so it carries no physical label: a head's
    // label comes from head_identity().
    const bool lanes = tools_are_lanes();
    for (auto& tool : tools_) {
        tool.display_label = lanes ? std::string() : noun_tool_label(tool.name, tool.index);
    }
    for (auto& tool : head_tools_) {
        tool.display_label = noun_tool_label(tool.name, tool.index);
    }
    lv_subject_set_int(&tools_version_, lv_subject_get_int(&tools_version_) + 1);
}

void ToolState::init_tools(const helix::PrinterDiscovery& hardware) {
    // Clear existing tools
    tools_.clear();

    // Every extruder heater that is a tool, sorted for index mapping. An extruder
    // marked Not a tool keeps its heater but is no tool.
    discovered_extruders_ = hardware.tool_extruder_names();
    std::sort(discovered_extruders_.begin(), discovered_extruders_.end());
    toolchanger_reports_mount_ = false;
    tool_numbers_.clear();
    head_tools_.clear();
    min_extrude_floor_c_ = 0;

    // init_tools enumerates tools from extruders/toolchanger — semantically
    // incompatible with an AMS-backend topology override. Drop any prior
    // override so callers see a consistent extruder-derived list.
    ams_topology_active_ = false;
    ams_topology_tool_count_ = 0;
    ams_topology_tool_to_slot_.clear();
    ams_topology_tool_extruder_.clear();
    ams_topology_tool_numbers_.clear();

    // Which offsets this printer keeps per toolhead, and the model that reads
    // them. Asked once, here, because this is the only place ToolState sees
    // the hardware; the status path has no PrinterDiscovery to hand.
    offset_reader_ = helix::tool_offsets::resolve_reader(hardware);
    std::string axes;
    for (Axis axis : kAllAxes) {
        const bool supported = helix::tool_offsets::supports_axis(hardware, axis);
        lv_subject_set_int(get_per_tool_axis_supported_subject(axis), supported ? 1 : 0);
        firmware_staged_axes_[axis_index(axis)] =
            helix::tool_offsets::firmware_stages_axis(hardware, axis);
        if (follows_axis(axis)) {
            axes += axis_letter(axis);
        }
    }
    if (!axes.empty()) {
        spdlog::info("[ToolState] Per-tool offsets via {} (axes: {})",
                     helix::tool_offsets::provider_name(hardware), axes);
    }

    const std::vector<helix::tool_topology::FixedTool> fixed_tools =
        helix::tool_topology::fixed_toolheads(hardware);
    if (!fixed_tools.empty()) {
        // Firmware-fixed toolheads: no `tool T<n>` objects to enumerate.
        spdlog::info("[ToolState] {} fixed toolheads via {}", fixed_tools.size(),
                     helix::tool_topology::provider_name(hardware));
        for (size_t i = 0; i < fixed_tools.size(); ++i) {
            const int index = static_cast<int>(i);
            ToolInfo tool;
            tool.index = index;
            tool.name = helix::ui::tool_label(index);
            tool.display_label = noun_tool_label(tool.name, index);
            tool.extruder_name = fixed_tools[i].extruder;
            tool.heater_name = fixed_tools[i].heater;
            if (!fixed_tools[i].fan.empty()) {
                tool.fan_name = fixed_tools[i].fan;
            }
            spdlog::debug("[ToolState] Fixed tool {}: extruder={}, fan={}", index,
                          tool.extruder_name.value_or("none"), tool.fan_name.value_or("none"));
            tools_.push_back(std::move(tool));
        }
    } else if (!hardware.tool_names().empty()) {
        // Tool changer: create N tools from discovered tool names.
        //
        // Not gated on has_tool_changer(). Tool names only ever come from
        // [tool N] objects or, on a changer whose extra does the swapping
        // itself, from the extruder enumeration discovery ran for it - both mean
        // a changer, and a changer without klipper-toolchanger has no
        // [toolchanger] object to gate on.
        const auto& tool_names = hardware.tool_names();
        toolchanger_reports_mount_ = hardware.has_tool_changer();
        tool_numbers_ = hardware.tool_numbers();

        const std::vector<std::string>& extruder_names = discovered_extruders_;
        const helix::tool_heaters::Layout own_heaters = helix::tool_heaters::resolve(hardware);
        min_extrude_floor_c_ = own_heaters.min_extrude_c;

        for (int i = 0; i < static_cast<int>(tool_names.size()); ++i) {
            ToolInfo tool;
            tool.index = i;
            // The discovered name is the tool's real klipper identity (e.g. a
            // custom-named [tool Left]), so it is not always the generated
            // "T{i}" pattern and must not be overwritten.
            tool.name = tool_names[i];
            tool.display_label = noun_tool_label(tool.name, i);

            // Map extruder by index if available
            if (i < static_cast<int>(extruder_names.size())) {
                tool.extruder_name = extruder_names[i];
            } else {
                tool.extruder_name = std::nullopt;
            }

            tool.heater_name = std::nullopt;
            tool.fan_name = std::nullopt;
            // Tools that share an extruder are told apart by their own heaters.
            if (i < static_cast<int>(own_heaters.tools.size())) {
                const auto& own = own_heaters.tools[static_cast<size_t>(i)];
                tool.extruder_name = own.heater;
                tool.heater_name = own.heater;
                if (own.motor != own.heater) {
                    tool.shared_motor = own.motor;
                }
                if (!own.fan.empty()) {
                    tool.fan_name = own.fan;
                }
            }

            spdlog::debug("[ToolState] Tool {}: name={}, extruder={}", i, tool.name,
                          tool.extruder_name.value_or("none"));
            tools_.push_back(std::move(tool));
        }
    } else {
        // No tool changer: enumerate extruder heaters to support multi-extruder setups
        std::vector<std::string> extruder_names = discovered_extruders_;
        if (extruder_names.empty())
            extruder_names.push_back("extruder");

        for (int i = 0; i < static_cast<int>(extruder_names.size()); ++i) {
            ToolInfo tool;
            tool.index = i;
            tool.name = helix::ui::tool_label(i);
            tool.display_label = noun_tool_label(tool.name, i);
            tool.extruder_name = extruder_names[i];
            tool.heater_name = std::nullopt;

            spdlog::debug("[ToolState] Tool {}: name={}, extruder={}", i, tool.name,
                          tool.extruder_name.value_or("none"));
            tools_.push_back(std::move(tool));
        }
    }

    // T0 holds the head until a status frame says otherwise, except on a
    // klipper-toolchanger carriage, which may hold nothing at all: there no tool
    // is mounted until toolchanger.tool_number names one. active_tool_index_
    // and the per-tool flag are the same claim, so every branch above leaves
    // both to this one place. Set in only one of them they disagree, and
    // whichever a caller happens to read decides what it sees.
    active_tool_index_ = toolchanger_reports_mount_ ? -1 : 0;
    if (!tools_.empty()) {
        tools_[0].active = active_tool_index_ == 0;
        // Klipper's [fan] is the first extruder's part cooling fan. A branch
        // that knows the machine's own per-tool names (Snapmaker) has already
        // filled this in; everything else gets the one name always true of T0.
        if (!tools_[0].fan_name) {
            tools_[0].fan_name = "fan";
        }
    }
    // The printer's own tools, kept apart from any lane list a filament system
    // later lays over them: their status objects and offsets belong to heads.
    head_tools_ = tools_;

    invalidate_heads();

    // Update subjects
    lv_subject_set_int(&tool_count_, static_cast<int>(tools_.size()));
    lv_subject_set_int(&active_tool_, active_tool_index_);
    // tools_ was just rebuilt, so every dirty flag it carried is gone. Without
    // this the subject keeps its old value forever on a printer that no longer
    // has per-tool offsets — update_from_status()'s recompute is gated on
    // the *_supported trio, which init_tools() may have just cleared.
    refresh_any_tool_dirty();
    int version = lv_subject_get_int(&tools_version_) + 1;
    lv_subject_set_int(&tools_version_, version);

    // Tool badge formatting handled by UI-layer observer on tools_version_

    spdlog::debug("[ToolState] Initialized {} tools (version {})", tools_.size(), version);
}

void ToolState::set_ams_topology(const ToolTopology& topo) {
    if (!subjects_ready(subjects_initialized_, "set_ams_topology()")) {
        return;
    }

    bool needs_rebuild = !ams_topology_active_ || ams_topology_tool_count_ != topo.tool_count ||
                         ams_topology_tool_to_slot_ != topo.tool_to_slot ||
                         ams_topology_tool_extruder_ != topo.tool_extruder ||
                         ams_topology_tool_numbers_ != topo.tool_numbers;
    if (heads_share_heater_ != topo.heads_share_heater ||
        tools_are_lanes_ != topo.tools_are_lanes) {
        // Until the first topology, tools_ IS the printer's own tool list and
        // every offset write landed there. Lanes mode moves those reads to
        // head_tools_, and Moonraker resends only changed values, so carry
        // the offsets over now, by index.
        if (topo.tools_are_lanes && !ams_topology_active_) {
            for (size_t i = 0; i < head_tools_.size() && i < tools_.size(); ++i) {
                head_tools_[i].gcode_offsets = tools_[i].gcode_offsets;
            }
        }
        heads_share_heater_ = topo.heads_share_heater;
        tools_are_lanes_ = topo.tools_are_lanes;
        invalidate_heads();
    }

    ams_topology_active_ = true;
    ams_topology_tool_count_ = topo.tool_count;
    ams_topology_tool_to_slot_ = topo.tool_to_slot;
    ams_topology_tool_extruder_ = topo.tool_extruder;
    ams_topology_tool_numbers_ = topo.tool_numbers;

    if (needs_rebuild) {
        // Snapshot per-tool hardware mappings populated by init_tools() so we can
        // preserve them across the rebuild. Without this, ToolChanger printers
        // (which answer owns_tool_mapping_table() true and so trigger this
        // rebuild) lose their per-tool extruder/heater/fan assignments and revert
        // to the ToolInfo default extruder_name="extruder", breaking heater/fan
        // control.
        std::vector<ToolInfo> previous = std::move(tools_);
        tools_.clear();
        tools_.reserve(topo.tool_count);
        for (int i = 0; i < topo.tool_count; ++i) {
            ToolInfo t;
            t.index = i;
            // A head is named by the number it owns, which skips where the
            // printer's numbers do (T0, T2); position is the fallback.
            const int own_number = i < static_cast<int>(topo.tool_numbers.size())
                                       ? topo.tool_numbers[static_cast<size_t>(i)]
                                       : -1;
            const int label_index = own_number >= 0 ? own_number : i;
            t.name = helix::ui::tool_label(label_index);
            // A lane is no physical tool: its head's label is head_identity()'s.
            t.display_label =
                topo.tools_are_lanes ? std::string() : noun_tool_label(t.name, label_index);
            t.backend_index = 0; // fed by the filament system
            t.backend_slot =
                (i < static_cast<int>(topo.tool_to_slot.size())) ? topo.tool_to_slot[i] : -1;
            // Seated before the version bump below, so nothing that reads the
            // tools from that notification sees a rebuilt list with no seat.
            t.lane_seated = i < static_cast<int>(topo.tool_seated.size()) &&
                            topo.tool_seated[static_cast<size_t>(i)];
            // Carry over the hardware mappings init_tools set up, from the
            // tool that printed through the same extruder where the backend
            // names it. A hub feeds several lanes, and so several tools, into
            // one head, so tool i is not the i-th head and an index carry
            // would hand a lane another head's extruder, heater and fan.
            // A name discovery did not list is not a Klipper extruder (a
            // backend can report its own section name), so that tool keeps
            // the index carry and the extruder that came with it. Before
            // discovery has listed any, there is nothing to check a name
            // against and the backend's stands.
            const std::string extruder = i < static_cast<int>(topo.tool_extruder.size())
                                             ? topo.tool_extruder[static_cast<size_t>(i)]
                                             : std::string();
            const bool named =
                !extruder.empty() &&
                (discovered_extruders_.empty() ||
                 std::find(discovered_extruders_.begin(), discovered_extruders_.end(), extruder) !=
                     discovered_extruders_.end());
            const ToolInfo* hardware = nullptr;
            if (named) {
                for (const ToolInfo& p : previous) {
                    if (p.extruder_name && *p.extruder_name == extruder) {
                        hardware = &p;
                        break;
                    }
                }
            } else if (i < static_cast<int>(previous.size())) {
                hardware = &previous[static_cast<size_t>(i)];
            }
            if (hardware) {
                t.extruder_name = hardware->extruder_name;
                t.heater_name = hardware->heater_name;
                t.shared_motor = hardware->shared_motor;
                t.fan_name = hardware->fan_name;
                t.gcode_offsets = hardware->gcode_offsets;
            }
            if (named) {
                t.extruder_name = extruder;
            }
            tools_.push_back(std::move(t));
        }
        invalidate_heads();
        lv_subject_set_int(&tool_count_, static_cast<int>(tools_.size()));
        int version = lv_subject_get_int(&tools_version_) + 1;
        lv_subject_set_int(&tools_version_, version);
        spdlog::debug("[ToolState] AMS topology applied: {} tools (version {})", tools_.size(),
                      version);
    }

    // Which lane a head holds moves with every load and unload, without the
    // shape changing, so it is applied on every push and bumps no version.
    bool seated_changed = false;
    for (size_t i = 0; i < tools_.size(); ++i) {
        const bool seated = i < topo.tool_seated.size() && topo.tool_seated[i];
        if (tools_[i].lane_seated != seated) {
            tools_[i].lane_seated = seated;
            seated_changed = true;
        }
    }
    if (seated_changed) {
        invalidate_heads();
    }

    int new_active = topo.active_tool;
    const bool empty_carriage = topo.allows_empty_carriage && new_active == -1;
    if (!empty_carriage && (new_active < 0 || new_active >= static_cast<int>(tools_.size()))) {
        new_active = 0; // Out-of-range falls back to T0 (matches init_tools convention)
    }
    if (new_active != active_tool_index_) {
        active_tool_index_ = new_active;
        lv_subject_set_int(&active_tool_, active_tool_index_);
        spdlog::debug("[ToolState] AMS topology active tool: T{}", active_tool_index_);
    }
}

void ToolState::clear_ams_topology() {
    // Nothing to clear is not an error: set_ams_topology() refuses before init,
    // so an inactive topology is the normal state on early-exit shutdown paths.
    if (!ams_topology_active_)
        return;
    if (!subjects_ready(subjects_initialized_, "clear_ams_topology()")) {
        return;
    }
    ams_topology_active_ = false;
    ams_topology_tool_count_ = 0;
    ams_topology_tool_to_slot_.clear();
    ams_topology_tool_extruder_.clear();
    ams_topology_tool_numbers_.clear();
    heads_share_heater_ = false;
    tools_are_lanes_ = false;
    tools_.clear();
    invalidate_heads();
    active_tool_index_ = 0;
    lv_subject_set_int(&tool_count_, 0);
    lv_subject_set_int(&active_tool_, 0);
    // Same reason as init_tools(): the flags died with tools_.
    refresh_any_tool_dirty();
    int version = lv_subject_get_int(&tools_version_) + 1;
    lv_subject_set_int(&tools_version_, version);
    spdlog::debug("[ToolState] AMS topology cleared");
}

void ToolState::set_backend_active_tool(int index) {
    if (!subjects_ready(subjects_initialized_, "set_backend_active_tool()")) {
        return;
    }
    backend_owns_active_tool_ = true;
    if (index < 0 || index >= static_cast<int>(tools_.size())) {
        index = -1;
    }
    if (index != active_tool_index_) {
        active_tool_index_ = index;
        lv_subject_set_int(&active_tool_, active_tool_index_);
        spdlog::debug("[ToolState] Backend active tool: {}", active_tool_index_);
    }
}

void ToolState::clear_backend_active_tool() {
    if (!backend_owns_active_tool_) {
        return;
    }
    backend_owns_active_tool_ = false;
    // Without a backend an empty carriage is not a state this printer reports
    // unless klipper-toolchanger reports it, so T0 holds the head until a status
    // frame says otherwise.
    if (active_tool_index_ < 0 && !toolchanger_reports_mount_ && subjects_initialized_) {
        active_tool_index_ = 0;
        lv_subject_set_int(&active_tool_, active_tool_index_);
    }
    spdlog::debug("[ToolState] Backend released the active tool");
}

int ToolState::index_for_tool_number(int number) const {
    if (number < 0) {
        return -1;
    }
    if (tool_numbers_.empty()) {
        return number < static_cast<int>(tools_.size()) ? number : -1;
    }
    const auto it = std::find(tool_numbers_.begin(), tool_numbers_.end(), number);
    return it == tool_numbers_.end() ? -1 : static_cast<int>(it - tool_numbers_.begin());
}

std::optional<int> ToolState::gcode_tool_number(int tool_index) const {
    if (tool_index < 0 || tool_index >= tool_count() || !tool_numbers_pick_heads()) {
        return std::nullopt;
    }
    std::vector<int> numbers = tool_numbers_;
    // A tool changer's tools are its slots, in order, and only it knows what
    // ASSIGN_TOOL moved.
    AmsBackend* backend = AmsState::instance().get_backend();
    if (const auto* live = backend ? backend->as<IOwnToolNumbers>() : nullptr;
        live && ams_topology_active_) {
        numbers.clear();
        for (int slot = 0; slot < tool_count(); ++slot) {
            numbers.push_back(live->lane_gcode_tool_number(slot));
        }
    }
    if (std::all_of(numbers.begin(), numbers.end(), [](int n) { return n < 0; })) {
        return tool_index;
    }
    const auto i = static_cast<size_t>(tool_index);
    return i < numbers.size() && numbers[i] >= 0 ? std::optional<int>(numbers[i]) : std::nullopt;
}

std::string ToolState::own_part_fan_for_extruder(const std::string& extruder) const {
    std::string first, found;
    bool distinct = false;
    for (const auto& tool : tools_) {
        if (!tool.fan_name || tool.fan_name->empty()) {
            continue;
        }
        if (first.empty()) {
            first = *tool.fan_name;
        } else if (*tool.fan_name != first) {
            distinct = true;
        }
        if (found.empty() && tool.extruder_name && *tool.extruder_name == extruder) {
            found = *tool.fan_name;
        }
    }
    return distinct ? found : std::string();
}

void ToolState::update_from_status(const nlohmann::json& status) {
    if (tools_.empty()) {
        return;
    }

    bool changed = false;

    // Parse active tool from toolchanger object.
    // When AMS owns the active tool (e.g., AFC), ignore Klipper's toolchanger
    // view — the logical T-number is driven by the backend, not the printer.
    const bool frame_owns_active_tool = !ams_topology_active_ && !backend_owns_active_tool_;
    if (frame_owns_active_tool) {
        if (const auto* tc = json_util::find_object(status, "toolchanger")) {
            if (const auto tool_number = json_util::read_integer_field(*tc, "tool_number")) {
                const int number = *tool_number;
                const int new_index = index_for_tool_number(number);
                if (new_index < 0 && number >= 0) {
                    spdlog::debug("[ToolState] toolchanger.tool_number {} names no listed tool",
                                  number);
                }
                if (new_index != active_tool_index_) {
                    active_tool_index_ = new_index;
                    lv_subject_set_int(&active_tool_, active_tool_index_);
                    changed = true;
                    spdlog::debug("[ToolState] Active tool changed to {}", active_tool_index_);
                }
            }
        }
    }

    // Cross-check active tool from toolhead.extruder field.
    // This handles non-toolchanger multi-extruder setups where the active
    // extruder changes but there's no "toolchanger" object in status.
    // When AMS owns the active tool, ignore this too — the backend's tool index
    // is the source of truth, not Klipper's view of the physical extruder.
    // klipper-toolchanger's tool_number is the authority on what is mounted:
    // toolhead.extruder still names "extruder" on an empty carriage (#2058).
    if (frame_owns_active_tool && !toolchanger_reports_mount_) {
        if (const auto* toolhead = json_util::find_object(status, "toolhead")) {
            if (const auto extruder = json_util::read_field<std::string>(*toolhead, "extruder")) {
                const std::string& ext_name = *extruder;
                // Find which tool maps to this extruder
                for (int i = 0; i < static_cast<int>(tools_.size()); ++i) {
                    if (tools_[i].extruder_name.has_value() &&
                        tools_[i].extruder_name.value() == ext_name) {
                        if (i != active_tool_index_) {
                            active_tool_index_ = i;
                            lv_subject_set_int(&active_tool_, active_tool_index_);
                            changed = true;
                            spdlog::debug(
                                "[ToolState] Active tool updated to {} (from toolhead.extruder={})",
                                i, ext_name);
                        }
                        break;
                    }
                }
            }
        }
    }

    // Parse per-tool status updates. A `tool T<n>` object describes one of the
    // printer's own tools; where the tool list is lanes, lane T<n> is another
    // thing, so the objects update the printer's tools and never a lane.
    for (auto& tool : object_tools()) {
        std::string key = "tool " + tool.name;
        const auto* tool_obj = json_util::find_object(status, key.c_str());
        if (!tool_obj) {
            continue;
        }
        const auto& tool_status = *tool_obj;

        if (const auto active = json_util::read_field<bool>(tool_status, "active")) {
            bool val = *active;
            if (val != tool.active) {
                tool.active = val;
                changed = true;
            }
        }

        if (const auto mounted = json_util::read_field<bool>(tool_status, "mounted")) {
            bool val = *mounted;
            if (val != tool.mounted) {
                tool.mounted = val;
                changed = true;
            }
        }

        if (const auto detect_state =
                json_util::read_field<std::string>(tool_status, "detect_state")) {
            const std::string& ds = *detect_state;
            DetectState new_state = DetectState::UNAVAILABLE;
            // klipper-toolchanger spells DETECT_PRESENT "mounted"
            // (klipper/extras/toolchanger.py). "present" is what forks that
            // copied the older wording send; both mean the tool is on the
            // carriage. Anything else, DETECT_UNAVAILABLE included, stays
            // UNAVAILABLE.
            if (ds == "mounted" || ds == "present") {
                new_state = DetectState::PRESENT;
            } else if (ds == "absent") {
                new_state = DetectState::ABSENT;
            }
            if (new_state != tool.detect_state) {
                tool.detect_state = new_state;
                changed = true;
            }
        }

        // gcode_x/y/z_offset are NOT parsed here: which store is authoritative
        // is a per-firmware question helix::tool_offsets owns, and on a
        // MedusaHC the value on this object is not the one the machine prints
        // with. The per-tool offsets are read from the whole frame below.

        // A tool with a heater of its own reports the motor it shares, which names no nozzle.
        if (const auto extruder =
                tool.heater_name ? std::nullopt
                                 : json_util::read_field<std::string>(tool_status, "extruder")) {
            const std::string& ext = *extruder;
            std::optional<std::string> new_val = ext.empty() ? std::nullopt : std::optional(ext);
            if (new_val != tool.extruder_name) {
                tool.extruder_name = new_val;
                invalidate_heads();
                changed = true;
            }
        }

        if (const auto fan_name = json_util::read_field<std::string>(tool_status, "fan")) {
            const std::string& fan = *fan_name;
            std::optional<std::string> new_val = fan.empty() ? std::nullopt : std::optional(fan);
            if (new_val != tool.fan_name) {
                tool.fan_name = new_val;
                changed = true;
            }
        }
    }

    // Per-tool offsets, in their own pass over tools_ rather than inside the
    // loop above. That loop skips a tool whose `tool T<n>` object is not in
    // this frame, and on a firmware that keeps every tool's offset on ONE
    // object (see helix::tool_offsets) that would skip the offsets entirely.
    if (follows_any_axis()) {
        auto& offset_tools = object_tools();
        for (int i = 0; i < static_cast<int>(offset_tools.size()); ++i) {
            for (Axis axis : kAllAxes) {
                if (!follows_axis(axis)) {
                    continue;
                }
                auto microns = helix::tool_offsets::read_tool_offset_microns(
                    offset_reader_, status, axis, i, offset_tools[i].name);
                if (!microns) {
                    // No news. Moonraker republishes only what CHANGED, per
                    // field, so this is routine and must not be read as a
                    // reset to zero.
                    continue;
                }
                ToolAxisOffset& offset = offset_tools[i].gcode_offset(axis);
                const float mm = static_cast<float>(*microns) / 1000.0f;
                if (!offset.known) {
                    // First value seen for this axis is the persisted one: on
                    // a fresh connect the runtime offset IS what the config
                    // holds. Seeding the baseline here is what stops a
                    // freshly-connected printer from claiming unsaved work it
                    // does not have.
                    offset.saved_mm = mm;
                }
                if (offset.mm != mm || !offset.known) {
                    offset.mm = mm;
                    offset.known = true;
                    changed = true;
                }
            }
        }
        // After the reads, so the aggregate reflects every value this frame
        // carried.
        refresh_any_tool_dirty();
    }

    if (changed) {
        // Tool badge formatting handled by UI-layer observer on tools_version_
        int version = lv_subject_get_int(&tools_version_) + 1;
        lv_subject_set_int(&tools_version_, version);
        spdlog::trace("[ToolState] Status updated, version {}", version);
    }
}

bool ToolState::per_tool_offsets_supported() const {
    auto get = [](const helix::Subject& subject) { return lv_subject_get_int(&subject); };
    return get(per_tool_x_supported_) == 1 || get(per_tool_y_supported_) == 1 ||
           get(per_tool_z_supported_) == 1;
}

bool ToolState::follows_axis(Axis axis) const {
    // The getter and lv_subject_get_int take non-const pointers but only read.
    auto* self = const_cast<ToolState*>(this);
    return lv_subject_get_int(self->get_per_tool_axis_supported_subject(axis)) == 1 ||
           firmware_staged_axes_[axis_index(axis)];
}

bool ToolState::follows_any_axis() const {
    return per_tool_offsets_supported() ||
           std::any_of(firmware_staged_axes_.begin(), firmware_staged_axes_.end(),
                       [](bool staged) { return staged; });
}

void ToolState::query_tool_offsets(IMoonrakerClient* client,
                                   const helix::PrinterDiscovery& hardware,
                                   std::function<void()> on_applied) {
    if (!client || object_tools().empty() || !follows_any_axis()) {
        return;
    }

    // Every tool's own object, plus whatever else the firmware keeps its
    // offsets in. The module owns the second list so a machine that stores all
    // four on one macro is covered without naming it here.
    nlohmann::json objects = nlohmann::json::object();
    for (const auto& tool : object_tools()) {
        objects["tool " + tool.name] = nullptr;
    }
    for (const auto& obj : helix::tool_offsets::required_status_objects(hardware)) {
        objects[obj] = nullptr;
    }

    // The response lands on the WebSocket thread, so the parse is marshalled
    // back to the UI thread — update_from_status() writes subjects, and
    // lv_subject_set_int() off the main thread fires observers into LVGL
    // (CLAUDE.md § Threading invariant 1). bg_cb also drops the body if the
    // subjects were torn down while the request was in flight.
    auto cb = async_lifetime_.bg_cb(
        "ToolState::query_tool_offsets",
        [this, on_applied = std::move(on_applied)](const nlohmann::json& response) {
            const auto* status = json_util::find_path(response, "result", "status");
            if (!status) {
                spdlog::debug("[ToolState] Tool offset query returned no status");
                return;
            }
            update_from_status(*status);
            for (const auto& tool : object_tools()) {
                spdlog::debug(
                    "[ToolState] Seeded per-tool offsets from query: {} x={:.3f}{} "
                    "y={:.3f}{} z={:.3f}{}",
                    tool.name, tool.gcode_offset(Axis::X).mm,
                    tool.gcode_offset(Axis::X).known ? "" : "?", tool.gcode_offset(Axis::Y).mm,
                    tool.gcode_offset(Axis::Y).known ? "" : "?", tool.gcode_offset(Axis::Z).mm,
                    tool.gcode_offset(Axis::Z).known ? "" : "?");
            }
            if (on_applied) {
                on_applied();
            }
        });
    // Silent: every discovery pass asks again, a retried one included.
    client->send_jsonrpc(
        "printer.objects.query", nlohmann::json{{"objects", objects}}, std::move(cb),
        [](const MoonrakerError& err) {
            spdlog::debug("[ToolState] Tool offset query failed: {}", err.message);
        },
        0, /*silent=*/true);
}

std::vector<ToolInfo>& ToolState::object_tools() {
    return tools_are_lanes() ? head_tools_ : tools_;
}

const std::vector<ToolInfo>& ToolState::object_tools() const {
    return tools_are_lanes() ? head_tools_ : tools_;
}

int ToolState::offset_tool_for(int tool_index) const {
    if (!tools_are_lanes()) {
        return tool_index >= 0 && tool_index < static_cast<int>(tools_.size()) ? tool_index : -1;
    }
    // A lane's offset is its head's: the printer tool on the head's extruder.
    const std::string extruder = extruder_name_for_tool(tool_index);
    if (extruder.empty()) {
        return -1;
    }
    for (int i = 0; i < static_cast<int>(head_tools_.size()); ++i) {
        if (head_tools_[static_cast<size_t>(i)].extruder_name == extruder) {
            return i;
        }
    }
    return -1;
}

HeadIdentity ToolState::head_identity_for_offset_tool(int offset_tool) const {
    if (!tools_are_lanes()) {
        return head_identity_for_tool(offset_tool);
    }
    if (offset_tool < 0 || offset_tool >= static_cast<int>(head_tools_.size())) {
        return {};
    }
    const auto& extruder = head_tools_[static_cast<size_t>(offset_tool)].extruder_name;
    return extruder ? head_identity_for_extruder(*extruder) : HeadIdentity{};
}

std::vector<int> ToolState::dirty_tool_indices() const {
    std::vector<int> dirty;
    const auto& tools = object_tools();
    for (int i = 0; i < static_cast<int>(tools.size()); ++i) {
        for (Axis axis : kAllAxes) {
            if (tools[static_cast<size_t>(i)].gcode_offset(axis).dirty()) {
                dirty.push_back(i);
                break;
            }
        }
    }
    return dirty;
}

bool ToolState::tool_offset_dirty(int tool_index, Axis axis) const {
    const auto& tools = object_tools();
    if (tool_index < 0 || tool_index >= static_cast<int>(tools.size())) {
        return false;
    }
    return tools[static_cast<size_t>(tool_index)].gcode_offset(axis).dirty();
}

float ToolState::tool_offset_mm(int tool_index, Axis axis) const {
    if (!tool_offset_known(tool_index, axis)) {
        return 0.0f;
    }
    return object_tools()[static_cast<size_t>(tool_index)].gcode_offset(axis).mm;
}

bool ToolState::tool_offset_known(int tool_index, Axis axis) const {
    const auto& tools = object_tools();
    if (tool_index < 0 || tool_index >= static_cast<int>(tools.size())) {
        return false;
    }
    return tools[static_cast<size_t>(tool_index)].gcode_offset(axis).known;
}

void ToolState::set_tool_offset_local(int tool_index, Axis axis, int microns) {
    auto& tools = object_tools();
    if (tool_index < 0 || tool_index >= static_cast<int>(tools.size())) {
        return;
    }
    ToolAxisOffset& offset = tools[static_cast<size_t>(tool_index)].gcode_offset(axis);
    offset.mm = static_cast<float>(microns) / 1000.0f;
    offset.known = true;
    refresh_any_tool_dirty();
}

void ToolState::mark_tool_offsets_saved(int tool_index) {
    auto& tools = object_tools();
    if (tool_index < 0 || tool_index >= static_cast<int>(tools.size())) {
        return;
    }
    for (ToolAxisOffset& offset : tools[static_cast<size_t>(tool_index)].gcode_offsets) {
        offset.saved_mm = offset.mm;
    }
    refresh_any_tool_dirty();
}

void ToolState::snapshot_offsets_for_run() {
    run_offset_baseline_.clear();
    for (const ToolInfo& tool : object_tools()) {
        // An axis not read yet has no value to compare against: its first reading seeds
        // its saved baseline itself (update_from_status), so it is skipped.
        std::array<float, 3> mm{};
        for (Axis axis : kAllAxes) {
            const ToolAxisOffset& offset = tool.gcode_offset(axis);
            mm[static_cast<size_t>(axis_index(axis))] =
                offset.known ? offset.mm : std::numeric_limits<float>::quiet_NaN();
        }
        run_offset_baseline_.push_back(mm);
    }
}

void ToolState::mark_changed_since_snapshot_saved() {
    const auto& tools = object_tools();
    for (size_t i = 0; i < tools.size() && i < run_offset_baseline_.size(); ++i) {
        for (Axis axis : kAllAxes) {
            const auto a = static_cast<size_t>(axis_index(axis));
            const float before = run_offset_baseline_[i][a];
            if (!std::isnan(before) && tools[i].gcode_offset(axis).mm != before) {
                mark_tool_offsets_saved(static_cast<int>(i));
                break;
            }
        }
    }
    run_offset_baseline_.clear();
}

void ToolState::settle_run_offsets(IMoonrakerClient* client,
                                   const helix::PrinterDiscovery& hardware) {
    if (!client || object_tools().empty() || !follows_any_axis()) {
        mark_changed_since_snapshot_saved();
        return;
    }
    query_tool_offsets(client, hardware, [this]() { mark_changed_since_snapshot_saved(); });
}

void ToolState::refresh_any_tool_dirty() {
    const int any = dirty_tool_indices().empty() ? 0 : 1;
    lv_subject_set_int(&any_tool_offset_dirty_, any);
}

bool PhysicalHead::holds_tool(int tool_index) const {
    return std::find(tool_indices.begin(), tool_indices.end(), tool_index) != tool_indices.end();
}

int PhysicalHead::representative_tool(int active_tool) const {
    if (holds_tool(active_tool)) {
        return active_tool;
    }
    return seated_tool >= 0 ? seated_tool : tool_indices.front();
}

std::vector<PhysicalHead> physical_heads(const std::vector<ToolInfo>& tools,
                                         bool heads_share_heater, bool tools_are_lanes) {
    std::vector<PhysicalHead> heads;
    for (size_t i = 0; i < tools.size(); ++i) {
        const auto& extruder = tools[i].extruder_name;
        const bool named = extruder && !extruder->empty();
        auto shared = heads.end();
        if (named && !heads_share_heater) {
            shared = std::find_if(heads.begin(), heads.end(), [&](const PhysicalHead& h) {
                return h.extruder_name == extruder;
            });
        }
        if (shared == heads.end()) {
            heads.push_back({named ? extruder : std::nullopt, {}});
            shared = heads.end() - 1;
        }
        shared->tool_indices.push_back(static_cast<int>(i));
    }
    // Lane tools are numbered by whatever a lane map says, so the lowest lane
    // says nothing about where a head stands. The extruders do: "extruder",
    // "extruder1", ... in that order, with any head naming none after them.
    if (tools_are_lanes) {
        const auto position = [](const PhysicalHead& head) {
            const auto n =
                head.extruder_name ? tool_number_for_extruder(*head.extruder_name) : std::nullopt;
            return n.value_or(std::numeric_limits<int>::max());
        };
        helix::sort_small(heads.begin(), heads.end(),
                          [&](const PhysicalHead& a, const PhysicalHead& b) {
                              return position(a) < position(b);
                          });
    }
    for (PhysicalHead& head : heads) {
        int seated_count = 0;
        for (const int t : head.tool_indices) {
            if (tools[static_cast<size_t>(t)].lane_seated) {
                head.seated_tool = t;
                ++seated_count;
            }
        }
        if (seated_count > 1) {
            head.seated_tool = -1;
        }
    }
    return heads;
}

int head_index_for_tool(const std::vector<PhysicalHead>& heads, int tool_index) {
    for (size_t h = 0; h < heads.size(); ++h) {
        if (heads[h].holds_tool(tool_index)) {
            return static_cast<int>(h);
        }
    }
    return -1;
}

const std::vector<PhysicalHead>& ToolState::physical_heads() const {
    if (!heads_cache_) {
        heads_cache_ = helix::physical_heads(tools_, heads_share_heater(), tools_are_lanes());
    }
    return *heads_cache_;
}

bool ToolState::head_reads_heater(int head_index) const {
    const auto& heads = physical_heads();
    if (head_index < 0 || head_index >= static_cast<int>(heads.size()) ||
        !heads[static_cast<size_t>(head_index)].extruder_name) {
        return false;
    }
    return !heads_share_heater() ||
           heads[static_cast<size_t>(head_index)].holds_tool(active_tool_index_);
}

HeadIdentity head_identity(const std::vector<ToolInfo>& tools,
                           const std::vector<PhysicalHead>& heads, int head_index, int active_tool,
                           bool tools_are_lanes) {
    HeadIdentity id;
    if (head_index < 0 || head_index >= static_cast<int>(heads.size())) {
        return id;
    }
    const int rep = heads[static_cast<size_t>(head_index)].representative_tool(active_tool);
    if (rep < 0 || rep >= static_cast<int>(tools.size())) {
        return id;
    }
    const ToolInfo& tool = tools[static_cast<size_t>(rep)];
    if (!tools_are_lanes) {
        id.name = tool.name;
        id.index = rep;
        return id;
    }
    const PhysicalHead& head = heads[static_cast<size_t>(head_index)];
    const auto extruder =
        head.extruder_name ? tool_number_for_extruder(*head.extruder_name) : std::nullopt;
    id.index = extruder.value_or(head_index);
    id.lane_code = tool.name;
    return id;
}

HeadIdentity ToolState::head_identity(const PhysicalHead& head) const {
    const auto& heads = physical_heads();
    const int index =
        head.tool_indices.empty() ? -1 : head_index_for_tool(heads, head.tool_indices.front());
    return helix::head_identity(tools_, heads, index, active_tool_index_, tools_are_lanes());
}

HeadIdentity ToolState::head_identity_for_tool(int tool_index) const {
    const auto& heads = physical_heads();
    const int index = head_index_for_tool(heads, tool_index);
    return index < 0 ? HeadIdentity{} : head_identity(heads[static_cast<size_t>(index)]);
}

HeadIdentity ToolState::head_identity_for_extruder(const std::string& extruder_name) const {
    for (const PhysicalHead& head : physical_heads()) {
        if (head.extruder_name == extruder_name) {
            return head_identity(head);
        }
    }
    return {};
}

std::vector<PhysicalHead> ToolState::heated_heads() const {
    std::vector<PhysicalHead> heated;
    const auto& heads = physical_heads();
    for (size_t i = 0; i < heads.size(); ++i) {
        if (head_reads_heater(static_cast<int>(i))) {
            heated.push_back(heads[i]);
        }
    }
    // A shared heater with nothing mounted is still a heater: its lowest head
    // stands for it.
    if (heads_share_heater() && heated.empty()) {
        for (const PhysicalHead& head : heads) {
            if (head.extruder_name) {
                heated.push_back(head);
                break;
            }
        }
    }
    return heated;
}

void ToolState::invalidate_heads() {
    heads_cache_.reset();
    if (subjects_initialized_) {
        lv_subject_set_int(&extruder_count_, extruder_count());
        const int many = physical_heads().size() > static_cast<size_t>(kNarrowStripHeads) ? 1 : 0;
        if (lv_subject_get_int(&tool_heads_many_) != many) {
            lv_subject_set_int(&tool_heads_many_, many);
        }
    }
}

int ToolState::extruder_count() const {
    return static_cast<int>(heated_heads().size());
}

const ToolInfo* ToolState::active_tool() const {
    if (active_tool_index_ < 0 || active_tool_index_ >= static_cast<int>(tools_.size())) {
        return nullptr;
    }
    return &tools_[active_tool_index_];
}

std::string ToolState::nozzle_label() const {
    return nozzle_label(active_tool_index_);
}

std::string ToolState::nozzle_label(int tool_index) const {
    // Gated on physical extruders, not tool count: the label sits beside a
    // nozzle temperature readout in the controls and filament panels, so it
    // answers "which nozzle is this". set_ams_topology() expands tools_ to one
    // entry per filament lane, and every lane on a single-hotend printer feeds
    // the same nozzle - naming it after the loaded lane says nothing. Matches
    // the nozzle_icon badge gate in ui_ams_tool_text.
    if (!names_mounted_nozzle()) {
        return lv_tr("Nozzle");
    }
    const ToolInfo* tool = tool_index >= 0 && tool_index < static_cast<int>(tools_.size())
                               ? &tools_[static_cast<size_t>(tool_index)]
                               : nullptr;
    if (tool) {
        // The badge text, so this label and the nozzle badge, the extruder names
        // and the other-tools chip spell one nozzle one way: "Nozzle 2" or
        // "Nozzle T1" by the printer's tool number style, "Nozzle Left" for a
        // tool its owner named.
        const std::string suffix =
            helix::ui::active_head_badge_label(head_identity_for_tool(tool_index));
        if (!suffix.empty()) {
            return std::string(lv_tr("Nozzle")) + " " + suffix;
        }
    }
    return lv_tr("Nozzle");
}

bool ToolState::names_mounted_nozzle() const {
    return has_multiple_extruders() || (heads_share_heater() && has_multiple_toolheads());
}

// Tool badge formatting moved to UI layer (ui_ams_tool_text.cpp)

std::string ToolState::tool_name_for_extruder(const std::string& extruder_name) const {
    // A lane's name says which lane loads, not which head heats.
    if (tools_are_lanes()) {
        return head_identity_for_extruder(extruder_name).name;
    }
    if (heads_share_heater()) {
        const ToolInfo* tool = active_tool();
        return tool && tool->extruder_name == extruder_name ? tool->name : std::string();
    }
    for (const auto& tool : tools_) {
        if (tool.extruder_name && *tool.extruder_name == extruder_name) {
            return tool.name;
        }
    }
    return {};
}

std::string ToolState::extruder_name_for_tool(int tool_index) const {
    if (tool_index < 0 || tool_index >= static_cast<int>(tools_.size())) {
        return {};
    }
    return tools_[static_cast<size_t>(tool_index)].extruder_name.value_or("");
}

std::optional<int> ToolState::head_number_for_nozzle(const std::string& nozzle) const {
    if (const auto number = tool_number_for_extruder(nozzle)) {
        return number;
    }
    for (const auto& tool : object_tools()) {
        if (tool.extruder_name == nozzle) {
            return tool.index;
        }
    }
    return has_multiple_extruders() ? std::nullopt : std::optional<int>(0);
}

std::string ToolState::motor_for_nozzle(const std::string& nozzle) const {
    for (const auto& tool : object_tools()) {
        if (tool.shared_motor && tool.extruder_name == nozzle) {
            return *tool.shared_motor;
        }
    }
    return nozzle;
}

std::string ToolState::display_label_for_extruder(const std::string& extruder_name) const {
    if (tools_are_lanes()) {
        const HeadIdentity head = head_identity_for_extruder(extruder_name);
        return head.index < 0 ? std::string() : helix::ui::active_head_name_label(head);
    }
    if (heads_share_heater()) {
        const ToolInfo* tool = active_tool();
        // HEAD_LABEL_OK: tools_are_lanes() returned above, so a tool here is a head
        return tool && tool->extruder_name == extruder_name ? tool->display_label : std::string();
    }
    for (const auto& tool : tools_) {
        if (tool.extruder_name && *tool.extruder_name == extruder_name) {
            // HEAD_LABEL_OK: tools_are_lanes() returned above, so a tool here is a head
            return tool.display_label;
        }
    }
    return {};
}

void ToolState::request_tool_change(int tool_index, IMoonrakerAPI* api,
                                    std::function<void()> on_success,
                                    std::function<void(const std::string&)> on_error) {
    if (tool_index < 0 || tool_index >= static_cast<int>(tools_.size())) {
        if (on_error)
            on_error(
                ::fmt::format("Invalid tool index {} (have {} tools)", tool_index, tools_.size()));
        return;
    }

    if (tool_index == active_tool_index_) {
        spdlog::debug("[ToolState] Tool {} already active, ignoring", tool_index);
        if (on_success)
            on_success();
        return;
    }

    // Try AMS backend first — it handles tool changes independently of the API
    // (e.g., AFC, Happy Hare, toolchanger backends).
    // Skip the backend if it has no slots configured (e.g., AFC module loaded but no hardware)
    // or if this tool isn't in the backend's tool-to-slot map.
    auto* backend = AmsState::instance().get_backend();
    if (backend) {
        AmsSystemInfo info = backend->get_system_info();
        // Where the backend's topology built tools_, a tool is the backend's
        // when that topology routed it to a slot: the same map that put the
        // tool on its head. The system info map holds one tool per lane, so it
        // misses the extra T numbers of an AFC multi-tool lane (#2191).
        const std::vector<int>& tool_to_slot =
            ams_topology_active_ ? ams_topology_tool_to_slot_ : info.tool_to_slot_map;
        bool backend_manages_tool = info.total_slots > 0 &&
                                    tool_index < static_cast<int>(tool_to_slot.size()) &&
                                    tool_to_slot[static_cast<size_t>(tool_index)] >= 0;

        if (backend_manages_tool) {
            spdlog::info("[ToolState] Requesting tool change to T{} via AMS backend", tool_index);
            auto result = backend->change_tool(tool_index);
            if (result) {
                if (on_success)
                    on_success();
            } else {
                // display_text(), not user_msg: this callback is the only thing
                // the caller ever sees, so dropping the suggestion here means no
                // UI downstream can render it however good its toast is.
                if (on_error)
                    on_error(result.display_text());
            }
            return;
        }

        spdlog::debug("[ToolState] AMS backend present but doesn't manage T{}, using direct gcode",
                      tool_index);
    }

    if (!api) {
        if (on_error)
            on_error("No API connection");
        return;
    }

    // Fallback: Tn gcode for multi-extruder and toolchanger setups.
    // Klipper auto-defines Tn → ACTIVATE_EXTRUDER for plain multi-extruder,
    // and toolchanger plugins (ktcc, tapchanger, etc.) override Tn with
    // proper physical tool change logic.
    // HEAD_LABEL_OK: the printer's own Tn macro: the head change on plain multi-extruder and
    // toolchanger rigs, and the requested tool on a lane rig whose backend has no slot for it
    std::string gcode = helix::ui::tool_label(tool_index);
    spdlog::info("[ToolState] Requesting tool change to T{} via gcode", tool_index);

    api->execute_gcode(
        gcode,
        [on_success]() {
            if (on_success)
                on_success();
        },
        [on_error](const MoonrakerError& error) {
            if (!on_error)
                return;
            // on_error is UI-facing; Klipper's reply arrives on the WebSocket thread.
            helix::ui::run_on_main("ToolState::tool_change_error",
                                   [on_error, error]() { on_error(error.localized_message()); });
        });
}

} // namespace helix
