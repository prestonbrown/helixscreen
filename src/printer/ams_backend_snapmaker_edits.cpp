// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_error.h"
#include "app_globals.h"
#include "core/text_io.h"
#include "filament_database.h"
#include "filament_slot_override.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_api.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

namespace {

// Snapmaker's SUB_TYPE product lines. A spool_name is one of them or the user's own text.
constexpr std::array<std::string_view, 8> kKnownSubTypes = {
    "Basic", "Matte", "SnapSpeed", "Silk", "Support", "HF", "95A", "95A HF"};

// The vendor whose spools the product lines above name.
constexpr std::string_view kProductLineVendor = "Snapmaker";

[[nodiscard]] bool is_known_subtype(const std::string& s) {
    for (const auto& st : kKnownSubTypes) {
        if (s == st) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_product_line_vendor(const std::string& brand) {
    return helix::text_io::equals_ignore_case(brand, kProductLineVendor);
}

// The families the firmware's table marks soft, plus TPE and the generic "Flex" names. Its
// end-of-print macro skips a soft head.
constexpr std::array<std::string_view, 6> kSoftFamilies = {"TPU", "TPE",  "PEBA",
                                                           "PVA", "FLEX", "FLEXIBLE"};

/// The material database's group for flexible filament.
constexpr std::string_view kSoftCompatGroup = "TPU";

/// @p spool_name is a product line that @p brand cannot carry. An empty brand contradicts nothing.
[[nodiscard]] bool names_foreign_product_line(const std::string& spool_name,
                                              const std::string& brand) {
    return is_known_subtype(spool_name) && !brand.empty() && !is_product_line_vendor(brand);
}

/// Whether @p record says which spool the lane holds (a link, a brand or a
/// name), beyond the type and color it copies from the firmware.
[[nodiscard]] bool record_names_spool(const helix::ams::FilamentSlotOverride& record) {
    return has_tracked_spool(record) || !record.brand.empty() || !record.spool_name.empty();
}

} // namespace

/// Whether @p material is soft. The firmware's table has no row for a grade such as "TPU-85A", so
/// this asks the material database, then the family name when no letter follows it ("PVA+",
/// "TPU95A", not "TPUX").
bool is_soft_material(std::string_view material) {
    if (const auto info = filament::find_material(material);
        info && info->compat_group && kSoftCompatGroup == info->compat_group) {
        return true;
    }
    return std::any_of(kSoftFamilies.begin(), kSoftFamilies.end(), [&](std::string_view f) {
        if (material.size() < f.size() ||
            !helix::text_io::equals_ignore_case(material.substr(0, f.size()), f)) {
            return false;
        }
        return material.size() == f.size() ||
               !std::isalpha(static_cast<unsigned char>(material[f.size()]));
    });
}

/// Empty when the record's brand cannot carry the line: the firmware stores a placeholder SUB_TYPE
/// beside any other vendor's spool.
std::string tag_spool_name(const helix::ams::Observation& record) {
    std::string line = record.product_name.value_or(std::string{});
    if (names_foreign_product_line(line, record.brand.value_or(std::string{}))) {
        line.clear();
    }
    return line;
}

/// The spool name the lane's tag states, or empty; never an echo of an edit.
std::string tag_product_line(helix::ams::LaneId lane) {
    const std::optional<helix::ams::Observation> cache = helix::ams::lane_sources(lane).firmware;
    return cache.has_value() ? tag_spool_name(*cache) : std::string{};
}

AmsBackendSnapmaker::HeadEdit
AmsBackendSnapmaker::plan_head_edit_locked(int head, const SlotInfo& before,
                                           const SlotInfo& edited) const {
    HeadEdit plan;
    const auto idx = static_cast<size_t>(head);
    const int held_spool = spoollink_ ? task_spool_id_[idx].value_or(0) : 0;
    const int prior_spool = record_spool_locked(head);
    const int wanted_spool = std::max(edited.spoolman_id, 0);
    const bool relinked = spoollink_ && wanted_spool > 0 && wanted_spool != prior_spool;
    // SpoolLink writes the record of a head it links, so a new link sends
    // none, and a spool it already holds there sends nothing at all.
    if (!relinked) {
        plan.record = plan_record_write_locked(head, edited, before.material != edited.material);
    }
    const bool link = relinked && held_spool != wanted_spool;
    // SpoolLink ties a seated card to the spool it links, which is the
    // user's to decide (edit_follow_up()), so the head is linked past it.
    plan.past_card = link && !link_leaves_card_alone_locked(head, wanted_spool);
    if (plan.past_card) {
        plan.record = plan_link_past_card_locked(head, edited);
    }
    // A lane linked before SpoolLink heard of it. With a card seated this
    // would tie the card to the spool.
    const bool relink_unheard = spoollink_ && !relinked && !plan.record && wanted_spool > 0 &&
                                held_spool == 0 && !tag_has_card_[idx].value_or(true);
    // A link still on its way to SpoolLink is undone like one it holds.
    const bool link_out = spool_edit_out_locked(head) && spool_edit_[idx]->wanted > 0;
    const bool unlink =
        wanted_spool == 0 &&
        (link_out ||
         (held_spool > 0 && (prior_spool > 0 || firmware_spool_head_locked(held_spool) != head)));
    // The firmware may name a spool the lane has not followed yet: only an
    // unlink takes it off the head.
    if (plan.record && !relinked && !unlink && held_spool > 0 && !spool_edit_out_locked(head)) {
        plan.record->spool_id = held_spool;
    }
    // SpoolLink's link leaves the head's flow calibration alone. Every
    // other write here is a SET_PRINT_FILAMENT_CONFIG.
    plan.resets_flow = plan.record || unlink || plan.past_card;
    plan.moves_spool = relinked || unlink;
    plan.writes_record = plan.record || ((link || relink_unheard) && !edited.material.empty());
    plan.spool_changes = plan.record && spoollink_ && plan.record->spool_id != held_spool;
    if (plan.record) {
        // The write sets the spool id itself.
        plan.command =
            build_filament_config_gcode(head, edited, plan.record->force, plan.record->lines,
                                        plan.record->kept_subtype, plan.record->spool_id);
    } else if (plan.past_card || unlink) {
        // SET_SPOOL_ID with 0 would also take a seated card off its spool.
        plan.command = head_spool_gcode(head, wanted_spool);
        plan.spool_changes = true;
    } else if (link || relink_unheard) {
        plan.command = link_spool_gcode(head, wanted_spool);
        plan.spool_changes = true;
    }
    return plan;
}

helix::ams::EditPlan AmsBackendSnapmaker::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                           const SlotInfo& edited) const {
    const HeadEdit head = plan_head_edit_locked(slot_index, before, edited);
    helix::ams::EditPlan plan;
    // Refused, not held back: a held write would leave the lane showing a type the firmware
    // never took.
    if (head.resets_flow && record_writes_held_locked(slot_index)) {
        spdlog::info("{} head {} filament record edit refused while the heads are busy",
                     backend_log_tag(), slot_index);
        plan.refusal = AmsErrorHelper::busy_with_print();
        return plan;
    }
    plan.command = head.command;
    return plan;
}

std::function<void()> AmsBackendSnapmaker::on_edit_started_locked(int slot_index,
                                                                  const SlotInfo& before,
                                                                  const SlotInfo& edited) {
    const auto idx = static_cast<size_t>(slot_index);
    const HeadEdit plan = plan_head_edit_locked(slot_index, before, edited);
    // Left standing, a refused edit's own bookkeeping would write it to the
    // head again as a restore.
    auto put_back = [this, idx, inserted = insert_since_declaration_[idx],
                     card = card_linked_past_[idx], spool = spool_edit_[idx],
                     sent = sent_record_[idx]] {
        std::lock_guard<std::mutex> lock(mutex_);
        insert_since_declaration_[idx] = inserted;
        card_linked_past_[idx] = card;
        spool_edit_[idx] = spool;
        sent_record_[idx] = sent;
    };

    insert_since_declaration_[idx] = false;
    if (plan.moves_spool) {
        card_linked_past_[idx] = plan.past_card ? card_uid_[idx] : std::string{};
    }
    const int wanted_spool = std::max(edited.spoolman_id, 0);
    if (spool_edit_[idx] && spool_edit_[idx]->wanted != wanted_spool) {
        spool_edit_[idx].reset();
    }
    if (plan.spool_changes) {
        spool_edit_[idx] = SpoolEdit{wanted_spool, std::chrono::steady_clock::now() +
                                                       helix::ams::kPendingWriteTimeout};
    }
    if (plan.writes_record) {
        // This write is the record's restore until the firmware echoes it,
        // and a restore before that echo writes this edit again.
        record_restores_made_[idx] = 0;
        note_record_written_locked(idx);
        sent_record_[idx] =
            SentRecord{edited.material, edited.color_rgb & 0xFFFFFFu, edited.translucent,
                       /*unechoed=*/true, task_type_[idx].value_or("")};
    } else if (task_type_[idx].has_value()) {
        // The record already states this edit, or a tag owns it.
        forget_unechoed_edit_locked(idx);
    }
    return put_back;
}

namespace {

/// The stock screen offers only these two vendors, and other Snapmaker tools compare the field.
std::pair<std::string, std::string> record_vendor_subtype(const SlotInfo& slot,
                                                          const std::string& kept_subtype = {}) {
    std::string vendor =
        is_product_line_vendor(slot.brand) ? std::string(kProductLineVendor) : "Generic";
    std::string subtype = is_known_subtype(slot.spool_name) ? slot.spool_name
                          : kept_subtype.empty()            ? "Basic"
                                                            : kept_subtype;
    return {std::move(vendor), std::move(subtype)};
}

} // namespace

std::string AmsBackendSnapmaker::build_filament_config_gcode(int head, const SlotInfo& slot,
                                                             bool force, RecordLines lines,
                                                             const std::string& kept_subtype,
                                                             int spool_id) {
    if (is_unset_task_field(slot.material) ||
        !IMoonrakerAPI::is_safe_material_param(slot.material)) {
        return {};
    }
    const auto [vendor, subtype] = record_vendor_subtype(slot, kept_subtype);
    std::string tail = spool_id > 0 ? fmt::format(" FILAMENT_SPOOL_ID={}", spool_id) : "";
    tail += force ? " FORCE=1" : "";
    // Color goes on its own line, as the stock screen sends it. SOFT=1 marks a type the firmware's
    // table has no row for; SOFT=0 would override a row that knows better, so it is never sent.
    const char* soft_arg = is_soft_material(slot.material) ? " SOFT=1" : "";
    const std::string identity =
        fmt::format("SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER={} VENDOR={} FILAMENT_TYPE={} "
                    "FILAMENT_SUBTYPE={}{}{}",
                    head, vendor, IMoonrakerAPI::gcode_param_value(slot.material),
                    IMoonrakerAPI::gcode_param_value(subtype), soft_arg, tail);
    // The alpha byte carries translucency; the firmware keeps it in
    // filament_color_rgba and filament_color_multi.alpha.
    const std::string color = fmt::format(
        "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER={} FILAMENT_COLOR_RGBA={:06X}{:02X}{}", head,
        slot.color_rgb & 0xFFFFFFu, helix::filament_alpha(slot.translucent), tail);
    switch (lines) {
    case RecordLines::Identity:
        return identity;
    case RecordLines::Color:
        return color;
    case RecordLines::Both:
        break;
    }
    return identity + "\n" + color;
}

std::optional<bool> AmsBackendSnapmaker::record_write_needs_force_locked(int head) const {
    const auto idx = static_cast<size_t>(head);
    if (!task_official_[idx].value_or(false)) {
        // A head SpoolLink holds a spool for refuses a plain write too.
        return task_spool_id_[idx].value_or(0) > 0;
    }
    // filament_official alone does not mean a tag: the Extended Firmware's filament_detect/set
    // sets it and a later clear leaves it. Only a card the reader saw keeps its record.
    if (tag_has_card_[idx].value_or(true)) {
        return std::nullopt;
    }
    return true;
}

bool AmsBackendSnapmaker::record_writes_held_locked(int head) const {
    // Every record write runs FLOW_RESET_K on its head, resetting its pressure advance, and the
    // firmware never refuses one mid-print.
    if (calibration_holds_heads_locked()) {
        return true;
    }
    bool printing = false;
    bool paused = false;
    if (print_state_) {
        printing = *print_state_ == "printing";
        paused = *print_state_ == "paused";
    } else if (get_printer_state().are_subjects_initialized()) {
        // RAW_PRINT_STATE_OK: until this backend's frames name a state, what the job does to the
        // heads.
        const PrintJobState job = get_printer_state().print_state().get_print_job_state();
        printing = job == PrintJobState::PRINTING;
        paused = job == PrintJobState::PAUSED;
    } else {
        // A state nobody has read may be a print: busy until one is read.
        return true;
    }
    if (printing) {
        return true;
    }
    if (paused) {
        // The runout reload: the firmware forgot the type with the filament, and the resume has to
        // write one anyway.
        const auto idx = static_cast<size_t>(head);
        return !(task_type_[idx] && is_unset_task_field(*task_type_[idx]));
    }
    return false;
}

std::string AmsBackendSnapmaker::kept_subtype_locked(int head, const SlotInfo& info) const {
    const auto idx = static_cast<size_t>(head);
    // The editor has no field for most product lines, so a save naming none says
    // nothing about the sub-type: an unchanged filament keeps the one it holds.
    if (!is_known_subtype(info.spool_name) && task_type_[idx] && task_subtype_[idx] &&
        !is_unset_task_field(*task_subtype_[idx]) &&
        helix::text_io::equals_ignore_case(*task_type_[idx], info.material) &&
        (!task_vendor_[idx] || helix::text_io::equals_ignore_case(
                                   *task_vendor_[idx], record_vendor_subtype(info).first))) {
        return *task_subtype_[idx];
    }
    return {};
}

std::optional<AmsBackendSnapmaker::RecordWrite>
AmsBackendSnapmaker::plan_record_write_locked(int head, const SlotInfo& info,
                                              bool material_declared) const {
    const auto idx = static_cast<size_t>(head);
    const std::optional<bool> needs_force = record_write_needs_force_locked(head);
    if (!needs_force) {
        spdlog::debug("{} head {} holds an RFID tag's record; leaving it to the tag",
                      backend_log_tag(), head);
        return std::nullopt;
    }
    if (!IMoonrakerAPI::is_safe_material_param(info.material)) {
        spdlog::warn("{} head {} material '{}' cannot be sent as a gcode parameter",
                     backend_log_tag(), head, info.material);
        return std::nullopt;
    }
    const int spool_id = spoollink_ ? std::max(info.spoolman_id, 0) : 0;
    if (task_spool_id_[idx].value_or(0) > 0 && task_type_[idx] && task_color_[idx] &&
        helix::text_io::equals_ignore_case(*task_type_[idx], info.material)) {
        // SpoolLink wrote this record, with the maker's own vendor and sub-type,
        // which record_vendor_subtype() would coarsen. Only a color goes out.
        if (*task_color_[idx] == (info.color_rgb & 0xFFFFFFu) &&
            task_translucent_[idx] == info.translucent) {
            return std::nullopt;
        }
        return RecordWrite{*needs_force, RecordLines::Color, {}, spool_id};
    }
    std::string kept_subtype = kept_subtype_locked(head, info);
    RecordLines lines = RecordLines::Both;
    // Every line runs FLOW_RESET_K on the head, so a save that leaves the
    // firmware's record standing sends nothing, forced head or not.
    if (!task_type_[idx].has_value()) {
        if (!material_declared) {
            return std::nullopt;
        }
    } else {
        const auto [vendor, subtype] = record_vendor_subtype(info, kept_subtype);
        const bool identity_differs =
            is_unset_task_field(*task_type_[idx]) ||
            !helix::text_io::equals_ignore_case(*task_type_[idx], info.material) ||
            (task_vendor_[idx] &&
             !helix::text_io::equals_ignore_case(*task_vendor_[idx], vendor)) ||
            (task_subtype_[idx] &&
             !helix::text_io::equals_ignore_case(*task_subtype_[idx], subtype));
        // A color not seen yet goes out beside an identity change, and
        // never alone.
        const bool color_known = task_color_[idx].has_value();
        const bool color_differs =
            color_known && (*task_color_[idx] != (info.color_rgb & 0xFFFFFFu) ||
                            task_translucent_[idx] != info.translucent);
        if (identity_differs && (color_differs || !color_known)) {
            lines = RecordLines::Both;
        } else if (identity_differs) {
            lines = RecordLines::Identity;
        } else if (color_differs) {
            lines = RecordLines::Color;
        } else {
            return std::nullopt;
        }
    }
    // An official head is rewritten whole, so no line leaves the flag.
    if (*needs_force) {
        lines = RecordLines::Both;
    }
    return RecordWrite{*needs_force, lines, std::move(kept_subtype), spool_id};
}

bool AmsBackendSnapmaker::calibration_holds_heads_locked() const {
    return main_state_ && *main_state_ == snapmaker::nozzle_offset::kMainStateXyzOffsetCalibrate;
}

bool AmsBackendSnapmaker::heads_free_locked() const {
    if (calibration_holds_heads_locked()) {
        return false;
    }
    return print_state_ && *print_state_ != "printing" && *print_state_ != "paused";
}

std::vector<std::pair<int, std::string>> AmsBackendSnapmaker::official_flag_repairs_locked() {
    std::vector<std::pair<int, std::string>> out;
    // A forced rewrite runs FLOW_RESET_K, so it waits for a print state this
    // backend has read itself and that holds no head.
    if (system_info_.units.empty() || !heads_free_locked()) {
        return out;
    }
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        // SpoolLink flags the heads it fills official itself.
        if (official_repair_sent_[idx] || task_spool_id_[idx].value_or(0) > 0) {
            continue;
        }
        // A filled entry with no card, on a channel that has shown none this session, is an API
        // write's. An empty entry is also what a reader that is off reports for a real spool.
        if (!task_official_[idx].value_or(false) || !tag_names_identity_[idx].value_or(false) ||
            !tag_has_card_[idx].has_value() || *tag_has_card_[idx] || card_seen_[idx]) {
            continue;
        }
        // A record naming anything but this backend's own edit is another writer's choice.
        const auto& sent = sent_record_[idx];
        if (!sent || !task_type_[idx] ||
            !helix::text_io::equals_ignore_case(*task_type_[idx], sent->material)) {
            continue;
        }
        if (task_color_[idx] && *task_color_[idx] != sent->color_rgb) {
            continue;
        }
        const SlotInfo* slot = system_info_.units[0].get_slot(head);
        if (!slot) {
            continue;
        }
        std::string gcode = build_filament_config_gcode(
            head, *slot, /*force=*/true, RecordLines::Both, kept_subtype_locked(head, *slot));
        if (gcode.empty()) {
            continue;
        }
        official_repair_sent_[idx] = true;
        out.emplace_back(head, std::move(gcode));
    }
    return out;
}

std::vector<std::pair<int, std::string>> AmsBackendSnapmaker::record_restores_locked() {
    std::vector<std::pair<int, std::string>> out;
    // Every write runs FLOW_RESET_K on its head.
    if (system_info_.units.empty() || !heads_free_locked() || batch_.active) {
        return out;
    }
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        if (!task_type_[idx]) {
            continue;
        }
        if (!is_unset_task_field(*task_type_[idx])) {
            record_restore_sent_[idx] = false;
            record_restores_made_[idx] = 0;
            continue;
        }
        // A write the record never echoed was overtaken by a clear the
        // firmware queued before it: past the settle time it goes again.
        if (record_restore_sent_[idx] &&
            (record_restores_made_[idx] >= kMaxRecordRestores ||
             std::chrono::steady_clock::now() - record_restore_sent_at_[idx] <
                 kRecordRestoreSettle)) {
            continue;
        }
        // A read still pending may yet name a different spool than the
        // declaration.
        if (insert_since_declaration_[idx] || pending_insert_passes_[idx] > 0) {
            continue;
        }
        // The cleared record does not say the spool left: unload-at-end leaves it in the feeder. A
        // spool that went in since is one nobody has named.
        const bool spool_in_lane =
            (feed_presence_seen_[idx] && port_sensor_filament_present_[idx]) ||
            head_loaded_locked(head);
        if (!spool_in_lane ||
            helix::snapmaker::channel_state_in_progress(channel_snapshots_[idx].state)) {
            continue;
        }
        // The lane record copies every type the firmware states, so a type alone is no reason to
        // rewrite the head: only one an edit or a Spoolman link named, or an edit not stated yet.
        if (unechoed_edit_locked(head) == nullptr) {
            const auto ovr = overrides_.find(head);
            if (ovr == overrides_.end() || ovr->second.material.empty() ||
                !record_names_spool(ovr->second)) {
                continue;
            }
        }
        std::string gcode = unset_record_restore_locked(head);
        if (gcode.empty()) {
            continue;
        }
        if (record_restore_sent_[idx]) {
            spdlog::info("{} head {} record still names no filament {}s after write {} of {}; "
                         "writing the declaration again",
                         backend_log_tag(), head, kRecordRestoreSettle.count(),
                         record_restores_made_[idx], kMaxRecordRestores);
        }
        note_record_written_locked(idx);
        out.emplace_back(head, std::move(gcode));
    }
    return out;
}

void AmsBackendSnapmaker::note_record_written_locked(size_t idx) {
    record_restore_sent_[idx] = true;
    record_restore_sent_at_[idx] = std::chrono::steady_clock::now();
    ++record_restores_made_[idx];
}

const AmsBackendSnapmaker::SentRecord* AmsBackendSnapmaker::unechoed_edit_locked(int head) const {
    const auto& sent = sent_record_[static_cast<size_t>(head)];
    return sent && sent->unechoed ? &*sent : nullptr;
}

void AmsBackendSnapmaker::settle_unechoed_edit_locked(size_t idx) {
    auto& sent = sent_record_[idx];
    if (!sent || !sent->unechoed || !task_type_[idx] || is_unset_task_field(*task_type_[idx])) {
        return;
    }
    const std::string& type = *task_type_[idx];
    if (helix::text_io::equals_ignore_case(type, sent->material)) {
        if (!task_color_[idx] ||
            (*task_color_[idx] == sent->color_rgb && task_translucent_[idx] == sent->translucent)) {
            sent->unechoed = false;
        }
        return;
    }
    if (!helix::text_io::equals_ignore_case(type, sent->replaced_material)) {
        spdlog::debug("{} head {} record names {} over the unechoed edit {}; the edit stands down",
                      backend_log_tag(), idx, type, sent->material);
        sent->unechoed = false;
    }
}

void AmsBackendSnapmaker::forget_unechoed_edit_locked(size_t idx) {
    if (auto& sent = sent_record_[idx]) {
        sent->unechoed = false;
    }
}

std::string AmsBackendSnapmaker::unset_record_restore_locked(int head) const {
    const auto idx = static_cast<size_t>(head);
    if (!task_type_[idx].has_value() || !is_unset_task_field(*task_type_[idx])) {
        return {};
    }
    const std::optional<bool> needs_force = record_write_needs_force_locked(head);
    if (!needs_force) {
        return {};
    }
    const SlotInfo* slot =
        system_info_.units.empty() ? nullptr : system_info_.units[0].get_slot(head);
    if (!slot) {
        return {};
    }
    // The edit the firmware has not stated yet, else what it last stated itself.
    SlotInfo restore = *slot;
    if (const SentRecord* edit = unechoed_edit_locked(head)) {
        restore.material = edit->material;
        restore.color_rgb = edit->color_rgb;
        restore.translucent = edit->translucent;
    } else if (const auto ovr = overrides_.find(head); ovr != overrides_.end()) {
        if (!ovr->second.material.empty()) {
            restore.material = ovr->second.material;
        }
        if (ovr->second.color_set) {
            restore.color_rgb = ovr->second.color_rgb;
            // The reset record reads FF; the record kept the alpha.
            restore.translucent = ovr->second.translucent.value_or(slot->translucent);
        }
    }
    // The reset dropped SpoolLink's id too. A seated card brings its own spool back, and filament
    // that went in since may be another spool's, so its use is not charged here.
    const int linked =
        spoollink_ && !insert_since_declaration_[idx] ? record_spool_locked(head) : 0;
    const int spool_id = card_spool_[idx] == 0 || card_spool_[idx] == linked ? linked : 0;
    return build_filament_config_gcode(head, restore, *needs_force, RecordLines::Both, {},
                                       spool_id);
}

void AmsBackendSnapmaker::dispatch_record_scripts(
    const std::vector<std::pair<int, std::string>>& writes, const char* why) {
    if (!api_) {
        return;
    }
    const char* tag = backend_log_tag();
    for (const auto& [head, gcode] : writes) {
        spdlog::info("{} head {} {}", tag, head, why);
        api_->execute_gcode(
            gcode,
            [tag, h = head]() { spdlog::debug("{} head {} filament record written", tag, h); },
            [tag, h = head](const MoonrakerError& err) {
                spdlog::warn("{} head {} filament record write failed: {}", tag, h, err.message);
            },
            /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
            /*caller_surfaces_errors=*/false);
    }
}

std::vector<std::pair<int, std::string>>
AmsBackendSnapmaker::resume_record_repairs_locked(int active_slot) const {
    // extruders_used can read all false mid-print, so the heads the task
    // routes to are taken from its map as well, alongside the head paused on.
    std::array<bool, kNumTools> used{};
    for (size_t i = 0; i < extruders_used_.size() && i < used.size(); ++i) {
        used[i] = extruders_used_[i];
    }
    for (const int head : last_task_extruder_map_) {
        if (head >= 0 && head < kNumTools) {
            used[static_cast<size_t>(head)] = true;
        }
    }
    if (active_slot >= 0 && active_slot < kNumTools) {
        used[static_cast<size_t>(active_slot)] = true;
    }
    std::vector<std::pair<int, std::string>> out;
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        if (!used[idx]) {
            continue;
        }
        std::string gcode = unset_record_restore_locked(head);
        if (gcode.empty()) {
            continue;
        }
        spdlog::info("{} prepare_for_resume: head {} has no firmware filament type; "
                     "restoring {} before RESUME",
                     backend_log_tag(), head, system_info_.units[0].get_slot(head)->material);
        out.emplace_back(head, std::move(gcode));
    }
    return out;
}

void AmsBackendSnapmaker::send_resume_repairs_then(std::vector<std::pair<int, std::string>> repairs,
                                                   std::function<void()> next) {
    if (repairs.empty() || !api_) {
        next();
        return;
    }
    // One head per request, in order: a head the firmware refuses must not
    // drop the heads after it.
    const auto [head, gcode] = repairs.front();
    repairs.erase(repairs.begin());
    auto tok = lifetime_.token();
    const char* tag = backend_log_tag();
    auto rest = std::make_shared<std::vector<std::pair<int, std::string>>>(std::move(repairs));
    auto after = [this, tok, rest, next]() mutable {
        tok.defer("AmsBackendSnapmaker::send_resume_repairs_then",
                  [this, rest, next = std::move(next)]() mutable {
                      send_resume_repairs_then(std::move(*rest), std::move(next));
                  });
    };
    api_->execute_gcode(
        gcode, [after]() mutable { after(); },
        [after, tag, head = head](const MoonrakerError& err) mutable {
            spdlog::warn("{} prepare_for_resume: head {} filament record repair failed: {}", tag,
                         head, err.message);
            after();
        },
        // RESUME reports the refusal this repair failed to prevent.
        /*timeout_ms=*/0, /*silent=*/true, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
