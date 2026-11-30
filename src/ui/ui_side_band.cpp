// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_side_band.h"

#include "ui_ams_mini_status.h"
#include "ui_nav.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_panel_motion.h"

#include "ams_state.h"
#include "content_width_cap.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "target_tool.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <vector>

namespace helix::ui {

bool side_band_shows(SideBandContent content, bool ultrawide, bool lane_tray) {
    if (!ultrawide) {
        return false;
    }
    switch (content) {
    case SideBandContent::Motion:
        return true;
    case SideBandContent::Ams:
        return lane_tray;
    }
    return false;
}

namespace {

std::vector<SideBand*>& live_bands() {
    static std::vector<SideBand*> bands;
    return bands;
}

int theme_generation() {
    lv_subject_t* changed = theme_manager_get_changed_subject();
    return changed ? lv_subject_get_int(changed) : 0;
}

bool ultrawide_now() {
    lv_subject_t* s = lv_xml_get_subject(nullptr, "ui_is_ultrawide");
    return s && lv_subject_get_int(s) == 1;
}

/// The tree fills the band. Overlay trees are built hidden and sized for the
/// overlay stack; in the band they take the band's box instead.
void fill_band(lv_obj_t* root, lv_obj_t* band) {
    if (lv_obj_get_parent(root) != band) {
        lv_obj_set_parent(root, band);
    }
    // DECLARATIVE_OK: the band places a tree built for the overlay stack; its
    // size and visibility are what the navigation stack would otherwise set on push.
    lv_obj_set_size(root, lv_pct(100), lv_pct(100));
    lv_obj_set_align(root, LV_ALIGN_TOP_LEFT);
    lv_obj_set_hidden(root, false);
    if (const lv_xml_style_t* xs = lv_xml_get_style_by_name(nullptr, "styles.side_band_guest")) {
        lv_obj_add_style(root, const_cast<lv_style_t*>(&xs->style), LV_PART_MAIN);
    }
}

/// A tree on the navigation stack belongs to the overlay path until it leaves.
bool open_as_overlay(lv_obj_t* root) {
    return root && (nav::is_in_stack(root) || nav::is_push_pending(root));
}

class MotionGuest final : public SideBandGuest {
  public:
    lv_obj_t* attach(lv_obj_t* band) override {
        MotionPanel& motion = get_global_motion_panel();
        if (lv_obj_t* existing = motion.get_root()) {
            // Built for the overlay path; the band waits for it to be freed.
            return lv_obj_get_parent(existing) == band ? existing : nullptr;
        }
        if (!motion.are_subjects_initialized()) {
            motion.init_subjects();
        }
        motion.register_callbacks(); // XML callback slots are last-write-wins
        lv_obj_t* root = motion.create(band);
        if (root) {
            fill_band(root, band);
        }
        return root;
    }

    void detach() override {
        if (auto* motion = lazy_global_if_exists<MotionPanel>()) {
            motion->destroy_overlay_ui();
        }
    }

    IPanelLifecycle* lifecycle() override {
        return lazy_global_if_exists<MotionPanel>();
    }
};

/// The AMS view navigate_to_ams_panel() would open, built fresh in the band:
/// a cached tree laid out its slots for the overlay's width, and slots lay out
/// on activation, after the band is shown.
class AmsGuest final : public SideBandGuest {
  public:
    lv_obj_t* attach(lv_obj_t* band) override {
        auto* backend = AmsState::instance().get_backend();
        if (!backend) {
            return nullptr;
        }
        const AmsPanel* detail = get_existing_ams_panel();
        const auto* overview = lazy_global_if_exists<AmsOverviewPanel>();
        lv_obj_t* detail_root = detail ? detail->get_panel() : nullptr;
        lv_obj_t* overview_root = overview ? overview->get_panel() : nullptr;
        if (open_as_overlay(detail_root) || open_as_overlay(overview_root)) {
            return nullptr;
        }
        // One of the two serves a given unit count; neither cached tree is reused.
        if (detail_root) {
            destroy_ams_panel_ui();
        }
        if (overview_root) {
            destroy_ams_overview_panel_ui();
        }
        view_ = ams_view_for(backend->get_system_info());
        lv_obj_t* root = view_ == AmsView::Overview ? get_global_ams_overview_panel().get_panel()
                                                    : get_global_ams_panel().get_panel();
        if (root) {
            // The band owns this tree: building it registered it as a cached
            // overlay, which a hot reload would rebuild behind the band's back.
            // An overlay open builds its own tree and registers that one.
            nav::unregister_overlay(root);
            fill_band(root, band);
        }
        return root;
    }

    void detach() override {
        if (view_ == AmsView::Overview) {
            destroy_ams_overview_panel_ui();
        } else {
            destroy_ams_panel_ui();
        }
    }

    IPanelLifecycle* lifecycle() override {
        if (view_ == AmsView::Overview) {
            return lazy_global_if_exists<AmsOverviewPanel>();
        }
        return get_existing_ams_panel();
    }

    void on_host_left() override {
        if (view_ == AmsView::Overview) {
            if (auto* overview = lazy_global_if_exists<AmsOverviewPanel>()) {
                overview->return_to_overview();
            }
        }
    }

    bool stale() override {
        auto* backend = AmsState::instance().get_backend();
        return backend && ams_view_for(backend->get_system_info()) != view_;
    }

  private:
    AmsView view_ = AmsView::Detail;
};

} // namespace

std::unique_ptr<SideBandGuest> make_motion_side_band_guest() {
    return std::make_unique<MotionGuest>();
}

std::unique_ptr<SideBandGuest> make_ams_side_band_guest() {
    return std::make_unique<AmsGuest>();
}

SideBand::SideBand(SideBandContent content, std::unique_ptr<SideBandGuest> guest,
                   const char* subject_name, const char* hosted_subject_name)
    : content_(content), guest_(std::move(guest)), subject_name_(subject_name),
      hosted_subject_name_(hosted_subject_name) {
    live_bands().push_back(this);
}

SideBand::~SideBand() {
    auto& bands = live_bands();
    bands.erase(std::remove(bands.begin(), bands.end(), this), bands.end());
    lifetime_.invalidate();
    if (lv_is_initialized()) {
        if (lv_obj_t* band = band_.get()) {
            lv_obj_remove_event_cb_with_user_data(band, on_band_deleted, this);
        }
        if (lv_obj_t* root = host_root_.get()) {
            lv_obj_remove_event_cb_with_user_data(root, on_host_size_changed, this);
        }
    }
}

void SideBand::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(shows_subject_, 0, subject_name_, subjects_);
    UI_MANAGED_SUBJECT_INT(hosted_subject_, 0, hosted_subject_name_, subjects_);
    subjects_initialized_ = true;
}

void SideBand::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    ultrawide_observer_.reset();
    lane_tray_observer_.reset();
    lanes_observer_.reset();
    theme_observer_.reset();
    active_panel_observer_.reset();
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void SideBand::bind(lv_obj_t* host_root) {
    if (lv_obj_t* old = host_root_.get(); old && old != host_root) {
        lv_obj_remove_event_cb_with_user_data(old, on_host_size_changed, this);
    }
    if (lv_obj_t* old = band_.get()) {
        lv_obj_remove_event_cb_with_user_data(old, on_band_deleted, this);
    }
    host_root_ = host_root;
    main_ = host_root ? lv_obj_find_by_name(host_root, "side_band_main") : nullptr;
    band_ = host_root ? lv_obj_find_by_name(host_root, "side_band") : nullptr;
    if (!main_.get() || !band_.get()) {
        spdlog::error("[SideBand] host tree lacks side_band_main/side_band");
        return;
    }
    // LV_EVENT_DELETE and SIZE_CHANGED have no declarative form.
    lv_obj_add_event_cb(band_.get(), on_band_deleted, LV_EVENT_DELETE, this);
    lv_obj_add_event_cb(host_root, on_host_size_changed, LV_EVENT_SIZE_CHANGED, this);
    observe_inputs();
    refresh();
}

void SideBand::observe_inputs() {
    auto on_change = [](SideBand* self, int) { self->refresh(); };
    // ui_is_ultrawide is a theme global, deinited only after LVGL is gone.
    if (lv_subject_t* ultrawide = lv_xml_get_subject(nullptr, "ui_is_ultrawide")) {
        ultrawide_observer_ = observe<int>(ultrawide, this, on_change, subject_never_freed());
    }
    // A theme or mode change leaves the hosted tree in the old colors.
    if (lv_subject_t* theme = theme_manager_get_changed_subject()) {
        theme_observer_ = observe<int>(theme, this, on_change, subject_never_freed());
    }
    // Switching main panels from under an overlay leaves the host for real.
    active_panel_observer_ = observe<int>(
        nav::active_panel_subject(), this,
        [](SideBand* self, int panel) {
            if (self->covered_ && panel != self->panel_at_cover_) {
                self->covered_ = false;
                if (self->live_hosted()) {
                    self->guest_->on_host_left();
                }
            }
        },
        nav::subjects_lifetime());
    if (content_ != SideBandContent::Ams) {
        return;
    }
    // The lane tray's two inputs: TargetTool's published gate, and the lanes a
    // tray would draw (slots_version moves with lane presence).
    if (lv_subject_t* gate = lv_xml_get_subject(nullptr, "has_filament_system_or_multi_tool")) {
        lane_tray_observer_ =
            observe<int>(gate, this, on_change, TargetTool::instance().get_subjects_lifetime());
    }
    auto& ams = AmsState::instance();
    if (ams.are_subjects_initialized()) {
        lanes_observer_ = observe<int>(ams.get_slots_version_subject(), this, on_change,
                                       ams.get_subjects_lifetime());
    }
}

lv_obj_t* SideBand::live_hosted() const {
    lv_obj_t* hosted = hosted_.get();
    return hosted && lv_obj_get_parent(hosted) == band_.get() ? hosted : nullptr;
}

bool SideBand::uses_full_width() const {
    return ultrawide_now();
}

void SideBand::refresh() {
    const bool lane_tray = content_ == SideBandContent::Ams && has_lane_tray();
    room_ = has_room();
    shows_ = room_ && side_band_shows(content_, ultrawide_now(), lane_tray);
    fit_main_column();

    // The guest's tree went away without the band (a theme change, memory
    // pressure, a printer switch): its lifecycle already wound itself down,
    // and the band holds nothing now.
    if (hosted_.get() && !live_hosted()) {
        hosted_.reset();
        if (subjects_initialized_) {
            lv_subject_set_int(&hosted_subject_, 0);
        }
    }
    if (guest_active_ && !hosted_.get()) {
        guest_active_ = false;
    }

    if (hosted_.get() && (theme_generation() != theme_gen_ || guest_->stale())) {
        spdlog::debug("[SideBand] hosted tree is stale; rebuilding");
        detach_guest();
    }

    if (!shows_) {
        detach_guest();
    } else if (host_active_) {
        attach_guest();
        // Shown before the guest activates: a guest lays out on activation
        // (the AMS slots) and a hidden band has no size.
        publish();
        if (hosted_.get()) {
            lv_obj_update_layout(hosted_.get());
        }
        activate_guest();
    }
    publish();
}

void SideBand::publish() {
    // The band shows only with content in it: a guest that cannot be built (an
    // AMS gate with no backend yet) leaves the host exactly as it was.
    const int value = shows_ && live_hosted() ? 1 : 0;
    if (subjects_initialized_ && lv_subject_get_int(&shows_subject_) != value) {
        lv_subject_set_int(&shows_subject_, value);
    }
}

helix::SideBandLayout SideBand::layout() const {
    lv_obj_t* root = host_root_.get();
    if (!root) {
        return {0, false};
    }
    if (lv_obj_get_width(root) == 0) {
        // Bound before its first layout pass: measure it now.
        lv_obj_update_layout(root);
    }
    lv_obj_t* screen = lv_obj_get_screen(root);
    const int32_t ver_res = screen ? lv_obj_get_height(screen) : 0;
    return side_band_layout(lv_obj_get_content_width(root), live_content_max_width(root), ver_res);
}

bool SideBand::has_room() const {
    return layout().room;
}

void SideBand::fit_main_column() {
    lv_obj_t* main = main_.get();
    lv_obj_t* root = host_root_.get();
    if (!main || !root) {
        return;
    }
    // DECLARATIVE_OK: the column width is a live per-screen number. A host whose
    // band is not showing is a band-less page: it takes panel_content_width().
    int32_t width = lv_pct(100);
    if (ultrawide_now()) {
        width = shows_ ? layout().main_width
                       : panel_content_width(lv_obj_get_content_width(root),
                                             live_content_max_width(root));
    }
    if (lv_obj_get_style_width(main, LV_PART_MAIN) != width) {
        lv_obj_set_width(main, width);
    }
}

void SideBand::attach_guest() {
    lv_obj_t* band = band_.get();
    if (hosted_.get() || !band) {
        return;
    }
    const int theme_gen = theme_generation();
    lv_obj_t* root = guest_->attach(band);
    if (!root) {
        spdlog::debug("[SideBand] content open elsewhere; the band waits for it");
        return;
    }
    hosted_ = root;
    theme_gen_ = theme_gen;
    // Only a tree that is now in the band hides its back button.
    if (subjects_initialized_) {
        lv_subject_set_int(&hosted_subject_, 1);
    }
    spdlog::debug("[SideBand] hosting {}", content_ == SideBandContent::Motion ? "Motion" : "AMS");
}

void SideBand::detach_guest() {
    if (!hosted_.get()) {
        guest_active_ = false;
        if (subjects_initialized_) {
            lv_subject_set_int(&hosted_subject_, 0);
        }
        return;
    }
    deactivate_guest(DeactivateReason::NavigateAway);
    hosted_.reset();
    guest_->detach();
    if (subjects_initialized_) {
        lv_subject_set_int(&hosted_subject_, 0);
    }
}

void SideBand::activate_guest() {
    if (guest_active_ || !hosted_.get()) {
        return;
    }
    if (IPanelLifecycle* view = guest_->lifecycle()) {
        guest_active_ = true;
        view->on_activate();
    }
}

void SideBand::deactivate_guest(DeactivateReason reason) {
    if (!guest_active_) {
        return;
    }
    guest_active_ = false;
    if (IPanelLifecycle* view = guest_->lifecycle()) {
        view->on_deactivate(reason);
    }
}

void SideBand::on_host_activate() {
    host_active_ = true;
    covered_ = false;
    refresh();
}

void SideBand::on_host_deactivate(DeactivateReason reason) {
    host_active_ = false;
    // An overlay over the host (and a screensaver) keeps the guest's place; a
    // switch to another main panel does not. The overlay case waits for the
    // active panel to change from under it (active_panel_observer_).
    const bool covered = nav::main_panel_covered();
    if (live_hosted() && reason == DeactivateReason::NavigateAway) {
        if (covered) {
            covered_ = true;
            panel_at_cover_ = lv_subject_get_int(nav::active_panel_subject());
        } else {
            guest_->on_host_left();
        }
    }
    deactivate_guest(reason);
    // A rebuild deletes the host tree, band and all: hand the guest's tree back first.
    if (reason == DeactivateReason::Rebuild) {
        detach_guest();
        publish();
    }
}

bool SideBand::take_open_request(SideBandContent content) {
    for (SideBand* band : live_bands()) {
        if (band->content_ != content || !band->live_hosted()) {
            continue;
        }
        if (band->host_active_ && band->shows_) {
            return true;
        }
        band->detach_guest();
        band->publish();
    }
    return false;
}

bool SideBand::takes_released(SideBandContent content) {
    for (SideBand* band : live_bands()) {
        if (band->content_ == content && band->host_active_ && band->shows_ &&
            !band->live_hosted()) {
            return true;
        }
    }
    return false;
}

void SideBand::notify_released(SideBandContent content) {
    for (SideBand* band : live_bands()) {
        if (band->content_ != content) {
            continue;
        }
        band->lifetime_.defer("SideBand::notify_released", [band]() {
            if (band->host_active_ && band->shows_ && !band->live_hosted()) {
                band->refresh();
            }
        });
    }
}

void SideBand::on_band_deleted(lv_event_t* e) {
    auto* self = static_cast<SideBand*>(lv_event_get_user_data(e));
    // The band's children go next. A tree still in it moves out first so the
    // guest frees it on its own path and never keeps a pointer to a freed tree.
    // band_ may already read null here (its WidgetRef hears the delete first).
    lv_obj_t* band = static_cast<lv_obj_t*>(lv_event_get_target(e));
    lv_obj_t* hosted = self->hosted_.get();
    if (hosted && lv_obj_get_parent(hosted) == band && !StaticPanelRegistry::is_destroying_all()) {
        self->detach_guest();
        self->publish();
    }
}

void SideBand::on_host_size_changed(lv_event_t* e) {
    auto* self = static_cast<SideBand*>(lv_event_get_user_data(e));
    self->fit_main_column();
    // A resize between two ultrawide sizes can open or close the room the band
    // needs without moving ui_is_ultrawide. Attaching builds a tree, which
    // waits until the layout pass that sent this event is over, and runs only
    // if a refresh in between has not already caught up.
    if (self->has_room() != self->room_) {
        self->lifetime_.defer("SideBand::on_host_size_changed", [self]() {
            if (self->subjects_initialized_ && self->has_room() != self->room_) {
                self->refresh();
            }
        });
    }
}

} // namespace helix::ui
