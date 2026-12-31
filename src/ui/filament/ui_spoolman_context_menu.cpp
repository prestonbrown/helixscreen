// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spoolman_context_menu.h"

#include "ui_callback_helpers.h"
#include "ui_plugin_menu_rows.h"
#include "ui_spool_row.h"

#include "ams_backend.h"
#include "ams_error.h"
#include "ams_next_spool.h"
#include "ams_state.h"
#include "core/error_reporting.h"
#include "core/subject.h"
#include "filament_op_execute.h"
#include "helix_psram_attr.h"
#include "plugin_menu_context.h"
#include "ui/ui_widget_helpers.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix::ui {

namespace {
// Bound only by the menu's XML and written only by on_created(); one menu is on
// screen at a time, so every owner shares them.
helix::WidgetSubjects s_subjects{"SpoolmanContextMenuSubjects",
                                 StaticSubjectRegistry::Lifetime::Process};
HELIX_PSRAM_BSS helix::Subject s_header_subject;
HELIX_PSRAM_BSS char s_header_buf[128];
// The list row's detail line, under the spool's name.
HELIX_PSRAM_BSS helix::Subject s_detail_subject;
HELIX_PSRAM_BSS char s_detail_buf[128];
// 0 for the active spool: it is feeding the printer.
HELIX_PSRAM_BSS helix::Subject s_archive_shown_subject;
// "Price: €24.99", hidden when neither the spool nor its filament has a price.
HELIX_PSRAM_BSS helix::Subject s_price_subject;
HELIX_PSRAM_BSS char s_price_buf[64];
HELIX_PSRAM_BSS helix::Subject s_price_shown_subject;
// Use for Next Load: 0 hidden (no filament system takes it), 1 offered,
// 2 refused right now, with the reason under it.
// Items a source may not offer: 1 shown, 0 left out.
HELIX_PSRAM_BSS helix::Subject s_set_active_shown_subject;
HELIX_PSRAM_BSS helix::Subject s_label_shown_subject;
HELIX_PSRAM_BSS helix::Subject s_duplicate_shown_subject;
HELIX_PSRAM_BSS helix::Subject s_next_load_subject;
HELIX_PSRAM_BSS helix::Subject s_next_load_reason_subject;
HELIX_PSRAM_BSS char s_next_load_reason_buf[96];
// Use: 0 hidden (the list fills no place), 1 offered, 2 refused right now.
HELIX_PSRAM_BSS helix::Subject s_use_subject;
HELIX_PSRAM_BSS helix::Subject s_use_text_subject;
HELIX_PSRAM_BSS char s_use_text_buf[96];
HELIX_PSRAM_BSS helix::Subject s_use_reason_subject;
HELIX_PSRAM_BSS char s_use_reason_buf[128];

void init_menu_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_STRING(s_header_subject, s_header_buf, "", "spoolman_menu_header",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_detail_subject, s_detail_buf, "", "spoolman_menu_detail",
                                  s_subjects);
        UI_MANAGED_SUBJECT_INT(s_archive_shown_subject, 1, "spoolman_menu_archive_shown",
                               s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_price_subject, s_price_buf, "", "spoolman_menu_price",
                                  s_subjects);
        UI_MANAGED_SUBJECT_INT(s_price_shown_subject, 0, "spoolman_menu_price_shown", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_set_active_shown_subject, 1, "spoolman_menu_set_active_shown",
                               s_subjects);
        UI_MANAGED_SUBJECT_INT(s_label_shown_subject, 1, "spoolman_menu_label_shown", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_duplicate_shown_subject, 1, "spoolman_menu_duplicate_shown",
                               s_subjects);
        UI_MANAGED_SUBJECT_INT(s_next_load_subject, 0, "spoolman_menu_next_load", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_next_load_reason_subject, s_next_load_reason_buf, "",
                                  "spoolman_menu_next_load_reason", s_subjects);
        UI_MANAGED_SUBJECT_INT(s_use_subject, 0, "spoolman_menu_use", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_use_text_subject, s_use_text_buf, "", "spoolman_menu_use_text",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_use_reason_subject, s_use_reason_buf, "",
                                  "spoolman_menu_use_reason", s_subjects);
    });
}
} // namespace

// Static member initialization
bool SpoolmanContextMenu::callbacks_registered_ = false;

// Construction / Destruction

SpoolmanContextMenu::SpoolmanContextMenu() {
    init_menu_subjects();
    spdlog::debug("[SpoolmanContextMenu] Constructed");
}

SpoolmanContextMenu::~SpoolmanContextMenu() {
    spdlog::trace("[SpoolmanContextMenu] Destroyed");
}

SpoolmanContextMenu::SpoolmanContextMenu(SpoolmanContextMenu&& other) noexcept
    : ContextMenu(std::move(other)), action_callback_(std::move(other.action_callback_)),
      pending_spool_(std::move(other.pending_spool_)), archive_allowed_(other.archive_allowed_),
      currency_(std::move(other.currency_)), caps_(other.caps_), use_(std::move(other.use_)) {}

SpoolmanContextMenu& SpoolmanContextMenu::operator=(SpoolmanContextMenu&& other) noexcept {
    if (this != &other) {
        // Let base class handle its state, including the active-menu registry
        ContextMenu::operator=(std::move(other));
        action_callback_ = std::move(other.action_callback_);
        pending_spool_ = std::move(other.pending_spool_);
        archive_allowed_ = other.archive_allowed_;
        currency_ = std::move(other.currency_);
        caps_ = other.caps_;
        use_ = std::move(other.use_);
    }
    return *this;
}

// Public API

void SpoolmanContextMenu::set_action_callback(ActionCallback callback) {
    action_callback_ = std::move(callback);
}

bool SpoolmanContextMenu::show_for_spool(lv_obj_t* parent, const SpoolInfo& spool,
                                         lv_obj_t* near_widget, bool allow_archive,
                                         const std::string& currency,
                                         const helix::SpoolSourceCaps& caps,
                                         std::optional<UseOffer> use) {
    register_callbacks();

    // Store spool info before base class calls on_created
    pending_spool_ = spool;
    archive_allowed_ = allow_archive;
    currency_ = currency;
    caps_ = caps;
    use_ = std::move(use);

    // Base class handles: XML creation, on_created callback, positioning, and
    // claiming the active-menu slot the static callbacks resolve through.
    // item_index = spool.id for action dispatch
    return show_around_widget(parent, spool.id, near_widget);
}

// ContextMenu override

void SpoolmanContextMenu::on_created(lv_obj_t* menu_obj) {
    lv_subject_set_string(&s_header_subject, pending_spool_.list_name().c_str());
    lv_subject_set_string(
        &s_detail_subject,
        spool_row_detail(pending_spool_, parse_spool_timestamp(pending_spool_.last_used)).c_str());
    lv_subject_set_int(&s_archive_shown_subject, archive_allowed_ ? 1 : 0);

    lv_subject_set_int(&s_use_subject, !use_ ? 0 : use_->refusal.empty() ? 1 : 2);
    lv_subject_set_string(&s_use_text_subject, use_ ? use_->text.c_str() : "");
    lv_subject_set_string(&s_use_reason_subject, use_ ? use_->refusal.c_str() : "");

    lv_subject_set_int(&s_set_active_shown_subject, caps_.active_spool ? 1 : 0);
    lv_subject_set_int(&s_label_shown_subject, caps_.labels ? 1 : 0);
    lv_subject_set_int(&s_duplicate_shown_subject, caps_.duplicate ? 1 : 0);

    const std::string price =
        caps_.price ? helix::format_price_with_currency(pending_spool_.effective_price(), currency_)
                    : std::string();
    const std::string price_line = price.empty() ? "" : fmt::format(lv_tr("Price: {}"), price);
    lv_subject_set_string(&s_price_subject, price_line.c_str());
    lv_subject_set_int(&s_price_shown_subject, price.empty() ? 0 : 1);

    const helix::INextSpoolAssign* next = next_spool_assign();
    const char* refusal = next ? next->next_spool_refusal() : nullptr;
    lv_subject_set_int(&s_next_load_subject, !next || !caps_.active_spool ? 0 : refusal ? 2 : 1);
    lv_subject_set_string(&s_next_load_reason_subject, refusal ? lv_tr(refusal) : "");

    if (plugin_menu::any_declared(plugin_menu::MenuKind::Spool)) {
        const plugin_menu::json context = plugin_menu::spool_context(pending_spool_);
        append_plugin_rows(*this, lv_obj_find_by_name(menu_obj, "plugin_rows"),
                           plugin_menu::resolve(plugin_menu::MenuKind::Spool, context), context);
    }

    // Prevent context menu buttons from triggering scroll on the underlying list
    lv_obj_set_scroll_on_focus(menu_obj, false);
    lv_obj_t* card = helix::ui::find_required(menu_obj, "context_menu", "SpoolmanContextMenu");
    if (card) {
        lv_obj_set_scroll_on_focus(card, false);
        uint32_t card_children = lv_obj_get_child_count(card);
        for (uint32_t i = 0; i < card_children; i++) {
            lv_obj_t* child = lv_obj_get_child(card, static_cast<int32_t>(i));
            if (child) {
                lv_obj_set_scroll_on_focus(child, false);
            }
        }
    }

    spdlog::debug("[SpoolmanContextMenu] Shown for spool {} ({})", pending_spool_.id,
                  pending_spool_.display_name());
}

// Event Handlers

void SpoolmanContextMenu::dispatch_spoolman_action(MenuAction action) {
    int spool_id = get_item_index();
    ActionCallback callback_copy = action_callback_;

    hide();

    if (callback_copy) {
        callback_copy(action, spool_id);
    }
}

void SpoolmanContextMenu::on_backdrop_clicked() {
    spdlog::debug("[SpoolmanContextMenu] Backdrop clicked");
    dispatch_spoolman_action(MenuAction::CANCELLED);
}

void SpoolmanContextMenu::handle_use() {
    spdlog::info("[SpoolmanContextMenu] Use requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::USE);
}

void SpoolmanContextMenu::handle_set_active() {
    spdlog::info("[SpoolmanContextMenu] Set active requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::SET_ACTIVE);
}

void SpoolmanContextMenu::handle_next_load() {
    spdlog::info("[SpoolmanContextMenu] Next load requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::NEXT_LOAD);
}

void SpoolmanContextMenu::handle_edit() {
    spdlog::info("[SpoolmanContextMenu] Edit requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::EDIT);
}

void SpoolmanContextMenu::handle_print_label() {
    spdlog::info("[SpoolmanContextMenu] Print label requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::PRINT_LABEL);
}

void SpoolmanContextMenu::handle_duplicate() {
    spdlog::info("[SpoolmanContextMenu] Duplicate requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::DUPLICATE);
}

void SpoolmanContextMenu::handle_archive() {
    spdlog::info("[SpoolmanContextMenu] Archive requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::ARCHIVE);
}

void SpoolmanContextMenu::handle_delete() {
    spdlog::info("[SpoolmanContextMenu] Delete requested for spool {}", get_item_index());
    dispatch_spoolman_action(MenuAction::DELETE);
}

// Static Callback Registration

void SpoolmanContextMenu::register_callbacks() {
    if (callbacks_registered_) {
        return;
    }

    register_xml_callbacks({
        {"spoolman_context_use_cb", on_use_cb},
        {"spoolman_context_set_active_cb", on_set_active_cb},
        {"spoolman_context_next_load_cb", on_next_load_cb},
        {"spoolman_context_edit_cb", on_edit_cb},
        {"spoolman_context_print_label_cb", on_print_label_cb},
        {"spoolman_context_duplicate_cb", on_duplicate_cb},
        {"spoolman_context_archive_cb", on_archive_cb},
        {"spoolman_context_delete_cb", on_delete_cb},
    });

    callbacks_registered_ = true;
    spdlog::debug("[SpoolmanContextMenu] Callbacks registered");
}

// Static Callbacks (Instance Lookup via ContextMenu::active())

SpoolmanContextMenu* SpoolmanContextMenu::get_active_instance() {
    auto* self = ContextMenu::active_as<SpoolmanContextMenu>();
    if (!self) {
        spdlog::warn("[SpoolmanContextMenu] No active instance for event");
    }
    return self;
}

void SpoolmanContextMenu::on_use_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_use();
    }
}

void SpoolmanContextMenu::on_set_active_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_set_active();
    }
}

void SpoolmanContextMenu::on_next_load_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_next_load();
    }
}

void SpoolmanContextMenu::on_edit_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_edit();
    }
}

void SpoolmanContextMenu::on_print_label_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_print_label();
    }
}

void SpoolmanContextMenu::on_duplicate_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_duplicate();
    }
}

void SpoolmanContextMenu::on_archive_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_archive();
    }
}

void SpoolmanContextMenu::on_delete_cb(lv_event_t* /*e*/) {
    auto* self = get_active_instance();
    if (self) {
        self->handle_delete();
    }
}

} // namespace helix::ui
