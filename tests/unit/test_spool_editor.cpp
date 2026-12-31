// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The spool editor's state model, row by row against the transition table in
// docs/devel/FILAMENT_MANAGEMENT.md § "The lane spool editor (ui_ams_edit_overlay)".

#include "spool_editor.h"
#include "spool_form.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

using K = EditorEvent::Kind;
using FX = EditorEffect::Kind;
using S = EditorScreen;

SlotInfo lane(SlotStatus status, int spool_id, const char* material, float remaining) {
    SlotInfo info;
    info.slot_index = 2;
    info.global_index = 2;
    info.status = status;
    info.spoolman_id = spool_id;
    info.material = material;
    info.brand = material[0] ? "Polymaker" : "";
    info.color_rgb = 0x2050A0;
    info.remaining_weight_g = remaining;
    info.total_weight_g = 1000;
    return info;
}

const SlotInfo kHeld = lane(SlotStatus::LOADED, 7, "PLA", 800);
const SlotInfo kEmpty = lane(SlotStatus::EMPTY, 0, "", -1);
const SlotInfo kRanOut = lane(SlotStatus::EMPTY, 7, "PLA", 0);

enum class Start {
    Empty,
    RanOut,
    Showing,
    ShowingRemove,
    Editing,
    EditingPage,
    EditingNew,
    EditingNewBlank,
    EditingAsked,
    EditingDiscard,
    EditingStripDiscard,
    Saving,
    SavingPick,
    SavingRemove
};

EditorEvent event(K kind) {
    EditorEvent e;
    e.kind = kind;
    return e;
}

SpoolEditor at(Start start, const SlotInfo& held = kHeld) {
    SpoolEditor editor;
    EditorEvent open = event(K::Open);
    open.read =
        start == Start::Empty || start == Start::EditingNew || start == Start::EditingNewBlank
            ? kEmpty
        : start == Start::RanOut ? kRanOut
                                 : held;
    (void)step(editor, open);
    const auto then = [&](K kind) {
        EditorEvent e = event(kind);
        e.page = SubScreen::Filament;
        e.slot = 4;
        e.asks_identity = start == Start::EditingAsked;
        e.last = kHeld;
        (void)step(editor, e);
    };
    switch (start) {
    case Start::ShowingRemove:
    case Start::SavingRemove:
        then(K::Remove);
        if (start == Start::SavingRemove) {
            then(K::Confirm);
        }
        break;
    case Start::EditingNew:
        then(K::SameAsLast);
        break;
    case Start::EditingNewBlank:
        then(K::New);
        break;
    case Start::SavingPick:
        then(K::ListPick);
        break;
    default:
        break;
    }
    if (start >= Start::Editing && start <= Start::Saving) {
        editor.form.working.pressure_advance = 0.04f;
    }
    if (start >= Start::Editing && start <= Start::EditingPage) {
        then(K::OpenPage);
        editor.form.detail_working.comment = "dry it";
        if (start == Start::Editing) {
            then(K::Back);
        }
    }
    if (start >= Start::EditingAsked && start <= Start::Saving) {
        editor.form.detail_working.comment = "dry it";
        editor.form.lane_working.backup = 3;
        then(start == Start::EditingAsked          ? K::Save
             : start == Start::EditingDiscard      ? K::Back
             : start == Start::EditingStripDiscard ? K::LaneStrip
                                                   : K::Save);
    }
    return editor;
}

} // namespace

TEST_CASE("each event lands where the table says", "[ams_edit_overlay][editor_state]") {
    struct Row {
        Start start;
        K event;
        S screen;
        SubScreen sub;
        std::optional<FX> first;
        bool other_backend = false;
        bool busy = false;
    };
    const SubScreen none = SubScreen::None;
    const std::optional<FX> nothing;
    const Row rows[] = {
        {Start::Empty, K::New, S::Editing, none, nothing},
        {Start::Empty, K::Remove, S::Empty, none, nothing},
        {Start::RanOut, K::Remove, S::Showing, none, FX::Ask},
        {Start::Empty, K::Back, S::Empty, none, FX::Close},
        {Start::Showing, K::Back, S::Showing, none, FX::Close},
        {Start::Showing, K::OpenPage, S::Showing, SubScreen::Filament, nothing},
        {Start::Showing, K::New, S::Editing, none, nothing},
        {Start::Showing, K::Remove, S::Showing, none, FX::Ask},
        {Start::ShowingRemove, K::Confirm, S::Saving, none, FX::Submit},
        {Start::ShowingRemove, K::Dismiss, S::Showing, none, nothing},
        {Start::Editing, K::Save, S::Saving, none, FX::Submit},
        {Start::Editing, K::Back, S::Editing, none, FX::Ask},
        {Start::Editing, K::New, S::Editing, none, nothing},
        {Start::EditingPage, K::Back, S::Editing, none, nothing},
        {Start::EditingNew, K::Save, S::Saving, none, FX::Submit},
        {Start::EditingNewBlank, K::Save, S::Editing, none, nothing},
        {Start::EditingAsked, K::Dismiss, S::Editing, none, nothing},
        {Start::EditingAsked, K::Update, S::Saving, none, FX::Submit},
        {Start::EditingDiscard, K::Confirm, S::Showing, none, FX::Close},
        {Start::EditingDiscard, K::Dismiss, S::Editing, none, nothing},
        {Start::Editing, K::LaneStrip, S::Editing, none, FX::Ask},
        {Start::EditingStripDiscard, K::Confirm, S::Showing, none, FX::SwitchHolder},
        {Start::Showing, K::LaneStrip, S::Showing, none, FX::SwitchHolder},
        {Start::Editing, K::LaneStrip, S::Editing, none, FX::Toast, false, true},
        {Start::Showing, K::Fix, S::Saving, none, FX::Submit},
        {Start::Editing, K::Fix, S::Editing, none, nothing},
        {Start::Editing, K::Left, S::Editing, none, FX::Toast},
        {Start::Editing, K::Read, S::Editing, none, FX::Toast, true},
        {Start::Showing, K::Read, S::Showing, none, FX::Close, true},
        {Start::Saving, K::OpenPage, S::Saving, none, nothing},
        {Start::Saving, K::Back, S::Saving, none, FX::Close},
        {Start::Saving, K::Saved, S::Showing, none, FX::Close},
        {Start::Saving, K::Failed, S::Editing, none, nothing},
        {Start::SavingPick, K::Saved, S::Showing, none, FX::Close},
        {Start::SavingPick, K::Failed, S::Showing, none, FX::FetchRecord},
        {Start::SavingRemove, K::Saved, S::Empty, none, nothing},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.start), static_cast<int>(row.event));
        SpoolEditor editor = at(row.start);
        EditorEvent e = event(row.event);
        e.page = SubScreen::Filament;
        e.slot = 4;
        e.tracked = true;
        e.read = row.start == Start::SavingRemove ? kEmpty : kHeld;
        e.generation = row.other_backend ? 1 : 0;
        e.busy = row.busy;
        const auto effects = step(editor, e);
        CHECK(screen(editor) == row.screen);
        CHECK(editor.state.sub == row.sub);
        CHECK((effects.empty() ? nothing : std::optional<FX>(effects.front().kind)) == row.first);
    }
}

TEST_CASE("a printer read under each state", "[ams_edit_overlay][editor_state]") {
    enum class Read { Weight, Pulled, Loaded, Cleared, Other, Record };
    struct Row {
        Start start;
        Read read;
        S screen;
        bool draft_kept;
        float weight_shown;
        bool unlinked = false;
    };
    const Row rows[] = {
        {Start::Showing, Read::Weight, S::Showing, false, 500},
        {Start::Showing, Read::Pulled, S::Showing, false, 800},
        {Start::Showing, Read::Other, S::Showing, false, 300},
        {Start::Showing, Read::Record, S::Showing, false, 800},
        {Start::Empty, Read::Other, S::Showing, false, 300},
        {Start::Editing, Read::Weight, S::Editing, true, 500},
        {Start::Editing, Read::Pulled, S::Editing, true, 800},
        {Start::Editing, Read::Pulled, S::Editing, true, 800, true},
        {Start::Editing, Read::Loaded, S::Editing, true, 800, true},
        {Start::Editing, Read::Cleared, S::Editing, true, 800},
        {Start::Editing, Read::Other, S::Showing, false, 300},
        {Start::EditingAsked, Read::Other, S::Showing, false, 300},
        {Start::EditingStripDiscard, Read::Other, S::Showing, false, 300},
        {Start::Editing, Read::Record, S::Editing, true, 800},
        {Start::EditingNew, Read::Other, S::Editing, true, 1000},
        {Start::Saving, Read::Pulled, S::Saving, true, 800},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.start), static_cast<int>(row.read));
        SlotInfo held = kHeld;
        held.spoolman_id = row.unlinked ? 0 : held.spoolman_id;
        held.status = row.read == Read::Loaded ? SlotStatus::EMPTY : held.status;
        SpoolEditor editor = at(row.start, held);
        SlotInfo now = held;
        switch (row.read) {
        case Read::Weight:
            now.remaining_weight_g = 500;
            break;
        case Read::Pulled:
            now.status = SlotStatus::EMPTY;
            break;
        case Read::Loaded:
            now.status = SlotStatus::LOADED;
            break;
        case Read::Cleared:
            now = kEmpty;
            break;
        case Read::Other:
            now = lane(SlotStatus::LOADED, 9, "ABS", 300);
            break;
        case Read::Record:
            now.color_rgb = 0xD02020;
            break;
        }
        EditorEvent e = event(K::Read);
        e.read = now;
        (void)step(editor, e);
        CHECK(screen(editor) == row.screen);
        CHECK((editor.state.is_new || (editor.form.detail_working.comment == "dry it" &&
                                       editor.form.working.pressure_advance == 0.04f)) ==
              row.draft_kept);
        CHECK(editor.form.working.remaining_weight_g == row.weight_shown);
        // A spool put back writes only the lane, so edits for its record keep Save off.
        CHECK((save_block(editor) == SaveBlock::LeftLane) == (row.read == Read::Cleared));
        CHECK((screen(editor) == S::Editing ||
               (editor.state.question == EditorQuestion::None && !editor.state.discard_switch_to)));
    }
}

TEST_CASE("a spool size and empty weight typed reach Spoolman", "[ams_edit_overlay][spoolman]") {
    helix::ui::SpoolForm form;
    form.working.spoolman_id = 7;
    form.working.total_weight_g = 1000;
    form.working.remaining_weight_g = 1000;
    form.original = form.working;
    form.reseed_details();
    form.details_spool_id = 7;

    form.working.total_weight_g = form.working.remaining_weight_g = 250;
    form.detail_working.initial_weight_g = 250;
    form.detail_working.spool_weight_g = 180;

    SpoolChange change;
    form.describe_change(change, SpoolOp::Edit, false, true);
    CHECK(change.details_patch.value("initial_weight", 0.0) == 250.0);
    CHECK(change.details_patch.value("spool_weight", 0.0) == 180.0);
    CHECK(change.details_patch.value("remaining_weight", 0.0) == 250.0);
}
