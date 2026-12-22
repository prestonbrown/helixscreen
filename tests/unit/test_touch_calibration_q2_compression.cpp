// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC
//
// Qidi Q2 touch-calibration trap (prestonbrown/helixscreen#943).
//
// The Q2's digitizer over-advertises its ABS range, so the coarse scale applied
// before LVGL sees the event over-divides: every physical touch is reported at
// s * (physical position) for some s < 1, anchored at the TOP-LEFT of the panel.
// Nothing outside [0, s*W] x [0, s*H] can be addressed at all.
//
// The overlay must still give such a user a way out and a way to commit a calibration.
//
// The compression is modeled directly rather than through an indev: what
// matters is which screen rectangles a physically-possible touch can reach.

#include "ui_component_header_bar.h"
#include "ui_touch_calibration_overlay.h"

#include "../test_fixtures.h"
#include "../test_helpers/touch_calibration_overlay_test_access.h"
#include "../test_helpers/touch_calibration_panel_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "misc/lv_event_private.h" // lv_event_dsc_t::filter — no public accessor
#include "touch_calibration.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_session.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using Catch::Approx;

namespace {

// Micro-tier geometry that reproduces the Q2 panel.
constexpr int32_t kMicroW = 480;
constexpr int32_t kMicroH = 272;

// The reported/physical ratio the reporter's panel exhibits. Any s < 1 anchored
// at the origin reproduces the trap; 0.6 is the suspected value.
constexpr double kCompression = 0.6;

/// Records what the session installs on the live input device, modelling the
/// backend: disable_affine() leaves the stored matrix intact, enable_affine()
/// re-activates whatever is stored.
struct FakeSink : helix::ICalibrationSink {
    helix::TouchCalibration stored{};
    bool affine_enabled = true;
    bool reject_apply = false;
    std::vector<std::string> ops;
    // The evdev stage. Unknown by default, so tests that do not model it never
    // see a solved range installed.
    helix::LiveTouchRange live{};

    helix::TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const helix::TouchCalibration& cal) override {
        if (!cal.valid || reject_apply) {
            ops.emplace_back("apply:rejected");
            return false;
        }
        stored = cal;
        affine_enabled = true;
        ops.emplace_back("apply");
        return true;
    }
    void disable_affine() override {
        affine_enabled = false;
        ops.emplace_back("disable");
    }
    void enable_affine() override {
        affine_enabled = true;
        ops.emplace_back("enable");
    }
    void clear_calibration() override {
        stored = helix::TouchCalibration{};
        ops.emplace_back("clear");
    }
    helix::LiveTouchRange current_touch_range() const override {
        return live;
    }
    bool apply_touch_range(bool swap, int min_x, int min_y, int max_x, int max_y,
                           helix::TouchRangeSource source) override {
        live.range = helix::TouchRangeSettings{true, swap, min_x, max_x, min_y, max_y};
        live.source = source;
        ops.emplace_back("range");
        return true;
    }
};

/// The matrix a Q2 ships with when nobody has calibrated it: identity. It does
/// nothing to undo the digitizer's compression, which is exactly why the user
/// opens the calibration screen in the first place.
helix::TouchCalibration identity_cal() {
    helix::TouchCalibration c{};
    c.a = 1.0f;
    c.b = 0.0f;
    c.c = 0.0f;
    c.d = 0.0f;
    c.e = 1.0f;
    c.f = 0.0f;
    c.valid = true;
    return c;
}

/// Can the digitizer emit this pre-affine coordinate at all? Under a top-left
/// anchored compression by `s`, a finger anywhere on the panel reports somewhere
/// in [0, s*(W-1)] x [0, s*(H-1)] and nowhere else.
bool reportable(const helix::Point& raw, double s) {
    return raw.x >= 0 && raw.y >= 0 && raw.x <= static_cast<int>((kMicroW - 1) * s) &&
           raw.y <= static_cast<int>((kMicroH - 1) * s);
}

/// Is the widget rect centred at (x,y) addressable through `cal`? Invert the
/// active matrix to recover the pre-affine coordinate a finger would have to
/// produce, then ask whether the digitizer can produce it.
bool screen_point_addressable(const helix::TouchCalibration& cal, int32_t x, int32_t y, double s) {
    helix::Point raw{};
    if (!helix::invert_transform_point(cal, {static_cast<int>(x), static_cast<int>(y)}, raw)) {
        return false;
    }
    return reportable(raw, s);
}

/// Does `obj` carry an event callback registered for exactly `code`? This is how
/// the XML <event_cb trigger="..."> wiring is pinned: LVGL exposes no filter
/// accessor, and the registered trampolines dispatch to the process-wide overlay
/// singleton rather than to a test-owned instance.
bool has_event_for(lv_obj_t* obj, lv_event_code_t code) {
    const uint32_t n = lv_obj_get_event_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc != nullptr && static_cast<lv_event_code_t>(dsc->filter) == code) {
            return true;
        }
    }
    return false;
}

lv_obj_t* hit_at(lv_obj_t* screen, int32_t x, int32_t y) {
    lv_point_t p{x, y};
    return lv_indev_search_obj(screen, &p);
}

std::string name_of(lv_obj_t* obj) {
    if (obj == nullptr)
        return "<null>";
    const char* n = lv_obj_get_name(obj);
    return n != nullptr ? n : "<unnamed>";
}

/// Builds a 480x272 display with the real header metrics and a fully wired
/// TouchCalibrationOverlay whose calibration handoffs land in `sink`.
class Q2CompressionFixture : public XMLTestFixture {
  public:
    Q2CompressionFixture() {
        REQUIRE(register_component("header_bar"));
        REQUIRE(register_component("overlay_panel"));
        REQUIRE(register_component("touch_calibration_overlay"));

        // The XML event trampolines dispatch to the process-wide overlay
        // singleton, so anything asserting real event WIRING has to observe that
        // instance. Initialise its subjects first (idempotent) so its handlers
        // never write through uninitialised lv_subject_t storage; the local
        // instance below then re-registers the same names into the XML scope and
        // is what the bindings in this fixture's widget tree resolve against.
        helix::ui::TouchCalibrationOverlay& wired = helix::ui::get_touch_calibration_overlay();
        wired.init_subjects();
        wired.register_callbacks();

        prev_display_ = lv_display_get_default();
        disp_ = lv_display_create(kMicroW, kMicroH);
        REQUIRE(disp_ != nullptr);
        lv_display_set_default(disp_);
        screen_ = lv_obj_create(nullptr);
        lv_screen_load(screen_);

        overlay_ = std::make_unique<helix::ui::TouchCalibrationOverlay>();
        overlay_->init_subjects();
        overlay_->register_callbacks();
        overlay_->set_calibration_sink(&sink_);

        root_ = overlay_->create(screen_);
        REQUIRE(root_ != nullptr);
        lv_obj_set_hidden(root_, false);

        // The runtime overlay_width_transient token is not registered in the
        // unit-test XML scope; pin full-screen geometry deterministically.
        lv_obj_set_align(root_, LV_ALIGN_TOP_LEFT);
        lv_obj_set_pos(root_, 0, 0);
        lv_obj_set_size(root_, kMicroW, kMicroH);

        lv_obj_t* header = lv_obj_find_by_name(root_, "overlay_header");
        REQUIRE(header != nullptr);
        ui_component_header_bar_setup(header, screen_);

        state_ = lv_xml_get_subject(nullptr, "touch_cal_state");
        REQUIRE(state_ != nullptr);

        panel_ = overlay_->get_panel();
        REQUIRE(panel_ != nullptr);
        panel_->set_screen_size(kMicroW, kMicroH);
        // Debounce off (sample on press): three on_press() calls per point commit that
        // point without a clock or release edge to model.
        helix::TouchCalibrationPanelTestAccess::set_debounce_enabled(*panel_, false);
    }

    ~Q2CompressionFixture() override {
        overlay_->cleanup();
        overlay_.reset();
        lv_display_set_default(prev_display_);
        lv_display_delete(disp_); // also deletes its screens + reparented widgets
    }

    Q2CompressionFixture(const Q2CompressionFixture&) = delete;
    Q2CompressionFixture& operator=(const Q2CompressionFixture&) = delete;

  protected:
    /// Production ordering: NavigationManager pushes the overlay while the state
    /// subject still reads IDLE, so on_activate() runs with the Cancel chip
    /// hidden. The pre-existing hit-test suite sets POINT_1 first and therefore
    /// never exercised this path.
    void activate_at_idle() {
        lv_subject_set_int(state_, 0);
        lv_obj_update_layout(screen_);
        overlay_->on_activate();
        lv_obj_update_layout(screen_);
    }

    /// Tap all three crosshairs with a finger, reporting compressed coordinates,
    /// and land the panel in VERIFY with a freshly solved matrix.
    void capture_three_points(double s) {
        panel_->start();
        for (int step = 0; step < 3; ++step) {
            const helix::Point target = panel_->get_target_position(step);
            const helix::Point raw{static_cast<int>(target.x * s), static_cast<int>(target.y * s)};
            for (int i = 0; i < panel_->get_progress().total_samples; ++i) {
                panel_->on_press(raw);
            }
        }
        lv_obj_update_layout(screen_);
    }

    /// The overlay instance the XML event trampolines actually reach, parked in
    /// a known-clean state (IDLE, sample-on-press) so a delivered event is
    /// visible as a state change on its panel.
    helix::TouchCalibrationPanel& wired_panel() {
        helix::ui::TouchCalibrationOverlay& wired = helix::ui::get_touch_calibration_overlay();
        helix::TouchCalibrationPanel* p = wired.get_panel();
        REQUIRE(p != nullptr);
        p->reset();
        helix::TouchCalibrationPanelTestAccess::set_debounce_enabled(*p, false);
        return *p;
    }

    lv_area_t coords_of(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(screen_, name);
        REQUIRE(o != nullptr);
        lv_area_t a{};
        lv_obj_get_coords(o, &a);
        return a;
    }

    FakeSink sink_;
    std::unique_ptr<helix::ui::TouchCalibrationOverlay> overlay_;
    helix::TouchCalibrationPanel* panel_ = nullptr;
    lv_display_t* prev_display_ = nullptr;
    lv_display_t* disp_ = nullptr;
    lv_obj_t* screen_ = nullptr;
    lv_obj_t* root_ = nullptr;
    lv_subject_t* state_ = nullptr;
};

} // namespace

// VERIFY must run under the matrix it is asking the user to verify

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Q2 compression: VERIFY installs the newly captured matrix, making Accept "
                 "reachable",
                 "[touch][calibration][943]") {
    sink_.stored = identity_cal();
    sink_.affine_enabled = true;

    activate_at_idle();
    capture_three_points(kCompression);

    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::VERIFY);
    const helix::TouchCalibration* fresh = panel_->get_calibration();
    REQUIRE(fresh != nullptr);
    REQUIRE(fresh->valid);

    // The solve must undo the compression: ~1/s on both diagonal terms.
    CHECK(fresh->a == Approx(1.0 / kCompression).epsilon(0.05));
    CHECK(fresh->e == Approx(1.0 / kCompression).epsilon(0.05));

    // Entering VERIFY installs the JUST-COMPUTED matrix, not the pre-session one.
    // Restoring the old matrix here is what made the whole screen unwinnable:
    // the only reason anyone opens it is that the stored matrix is the broken one.
    INFO("sink holds a=" << sink_.stored.a << " e=" << sink_.stored.e << ", fresh a=" << fresh->a);
    CHECK(sink_.affine_enabled);
    CHECK(sink_.stored.a == Approx(fresh->a).margin(1e-4));
    CHECK(sink_.stored.e == Approx(fresh->e).margin(1e-4));

    // The session backup is still armed, so Retry / dismiss / timeout revert.
    // (commit() happens only on Accept.)

    // --- Reachability of the bottom-anchored Accept button --------------------
    lv_subject_set_int(state_, 4); // kStateVerify
    lv_obj_update_layout(screen_);
    const lv_area_t accept = coords_of("btn_accept");
    const int32_t ax = (accept.x1 + accept.x2) / 2;
    const int32_t ay = (accept.y1 + accept.y2) / 2;
    INFO("Accept centre (" << ax << "," << ay << ")");

    // Accept sits below the compressed reachable region, so under the OLD matrix
    // no physical finger can address it — the user can never commit.
    CHECK_FALSE(screen_point_addressable(identity_cal(), ax, ay, kCompression));

    // Under the matrix VERIFY now installs, it is addressable.
    CHECK(screen_point_addressable(sink_.stored, ax, ay, kCompression));

    // Same for Retry, the other way out of VERIFY.
    const lv_area_t retry = coords_of("btn_retry");
    const int32_t rx = (retry.x1 + retry.x2) / 2;
    const int32_t ry = (retry.y1 + retry.y2) / 2;
    CHECK_FALSE(screen_point_addressable(identity_cal(), rx, ry, kCompression));
    CHECK(screen_point_addressable(sink_.stored, rx, ry, kCompression));
}

// an escape affordance deliverable everywhere a finger can reach

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Q2 compression: hold-anywhere abort is deliverable in capture and in VERIFY",
                 "[touch][calibration][943]") {
    activate_at_idle();
    const bool verify = GENERATE(false, true);
    CAPTURE(verify);

    lv_obj_t* capture = lv_obj_find_by_name(screen_, "touch_capture_overlay");
    REQUIRE(capture != nullptr);
    // The gesture is bound to a surface, not to a rectangle inside it. VERIFY
    // hides the capture surface, which would cover Accept and Retry.
    lv_obj_t* surface = capture;

    if (verify) {
        capture_three_points(kCompression);
        REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::VERIFY);
        CHECK(lv_obj_is_hidden(capture));
        surface = lv_obj_find_by_name(screen_, "calibration_content");
        REQUIRE(surface != nullptr);
    } else {
        // Every corner a compressed digitizer can address lands on the capture
        // surface, unlike any fixed chip.
        const int32_t max_x = static_cast<int32_t>((kMicroW - 1) * kCompression);
        const int32_t max_y = static_cast<int32_t>((kMicroH - 1) * kCompression);
        for (int32_t st = 1; st <= 3; ++st) {
            lv_subject_set_int(state_, st);
            lv_obj_update_layout(screen_);
            for (const helix::Point p :
                 {helix::Point{0, 0}, {max_x, 0}, {0, max_y}, {max_x, max_y}}) {
                lv_obj_t* got = hit_at(screen_, p.x, p.y);
                INFO("state " << st << " point (" << p.x << "," << p.y << ") -> " << name_of(got));
                REQUIRE(got == capture);
            }
        }
    }
    CHECK(has_event_for(surface, LV_EVENT_LONG_PRESSED_REPEAT));

    helix::TouchCalibrationPanel& wired = wired_panel();
    wired.start(); // POINT_1: a session in progress
    REQUIRE(wired.get_state() == helix::TouchCalibrationPanel::State::POINT_1);

    // A brief hold must not abort: calibration is nothing but taps, and a slow
    // finger on a target crosses LVGL's long-press threshold routinely.
    for (int i = 0; i < 3; ++i) {
        lv_obj_send_event(surface, LV_EVENT_LONG_PRESSED_REPEAT, nullptr);
    }
    CHECK(wired.get_state() == helix::TouchCalibrationPanel::State::POINT_1);
    for (int i = 0; i < 20; ++i) {
        lv_obj_send_event(surface, LV_EVENT_LONG_PRESSED_REPEAT, nullptr);
    }
    CHECK(wired.get_state() == helix::TouchCalibrationPanel::State::IDLE);
}

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Q2 compression: aborting from inside a dispatch defers the teardown",
                 "[touch][calibration][943]") {
    // abort_session() is reached from an LVGL event callback (the press-and-hold)
    // and from two lv_timer callbacks. Destroying or reparenting a widget
    // synchronously from there corrupts LVGL's event list — the crash family
    // behind #776, #190 and #80. The exit therefore has to be deferred, and
    // NavigationManager::go_back() provides that by wrapping its whole body in a
    // queue_update() lambda. This pins that contract: teardown moves `capture`,
    // so if the pop ever became synchronous the object LVGL is dispatching on
    // would be reparented mid-dispatch.
    auto& q = helix::ui::UpdateQueue::instance();

    activate_at_idle();
    lv_subject_set_int(state_, 1);
    lv_obj_update_layout(screen_);

    lv_obj_t* capture = lv_obj_find_by_name(screen_, "touch_capture_overlay");
    REQUIRE(capture != nullptr);
    lv_obj_t* const capture_parent = lv_obj_get_parent(capture);
    REQUIRE(capture_parent == screen_); // lifted to the screen root for capture

    panel_->start();
    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::POINT_1);

    // Normalise: anything activation queued is not what this test is about.
    helix::ui::UpdateQueueTestAccess::discard_pending(q);
    REQUIRE(helix::ui::UpdateQueueTestAccess::queue_empty(q));

    // Hold long enough to abort, exactly as the event callback would.
    for (int i = 0; i < 40; ++i) {
        overlay_->handle_hold_abort();
        if (panel_->get_state() == helix::TouchCalibrationPanel::State::IDLE) {
            break;
        }
    }
    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::IDLE);

    // The exit was requested...
    CHECK_FALSE(helix::ui::UpdateQueueTestAccess::queue_empty(q));
    // ...but nothing has been destroyed or moved yet.
    CHECK(helix::test::widget_in_tree(root_));
    CHECK(helix::test::widget_in_tree(capture));
    CHECK(lv_obj_get_parent(capture) == capture_parent);

    // Drop the deferred pop rather than running it: it closes over this
    // fixture's stack-owned widgets, and executing it after the test returns is
    // itself the use-after-free.
    helix::ui::UpdateQueueTestAccess::discard_pending(q);
}

TEST_CASE_METHOD(
    Q2CompressionFixture,
    "Q2 compression: the hold-to-cancel hint shows during capture and takes no touches",
    "[touch][calibration][943]") {
    // A guaranteed escape nobody can discover does not help a trapped user.
    activate_at_idle();
    lv_subject_set_int(state_, 1);
    lv_obj_update_layout(screen_);

    lv_obj_t* hint = lv_obj_find_by_name(screen_, "hold_hint");
    REQUIRE(hint != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(hint));
    CHECK_FALSE(lv_obj_is_clickable(hint));
}

// the VERIFY timeout loop must terminate

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Q2 compression: VERIFY timeouts are bounded, Retry clears the count",
                 "[touch][calibration][943]") {
    using State = helix::TouchCalibrationPanel::State;
    sink_.stored = identity_cal();
    activate_at_idle();
    const auto to_verify = [this]() {
        capture_three_points(kCompression);
        REQUIRE(panel_->get_state() == State::VERIFY);
    };

    // One free restart: the user may just have been slow.
    to_verify();
    helix::TouchCalibrationPanelTestAccess::fire_verify_timeout(*panel_);
    REQUIRE(panel_->get_state() == State::POINT_1);

    // Pressing Retry proves the buttons are reachable, so the count starts over.
    to_verify();
    overlay_->handle_retry_clicked();
    REQUIRE(panel_->get_state() == State::POINT_1);
    to_verify();
    helix::TouchCalibrationPanelTestAccess::fire_verify_timeout(*panel_);
    REQUIRE(panel_->get_state() == State::POINT_1);

    // A second expiry in a row aborts, and leaves touch usable.
    to_verify();
    const size_t ops_before_abort = sink_.ops.size();
    helix::TouchCalibrationPanelTestAccess::fire_verify_timeout(*panel_);
    CHECK(panel_->get_state() == State::IDLE);
    CHECK(std::find(sink_.ops.begin() + static_cast<long>(ops_before_abort), sink_.ops.end(),
                    "enable") != sink_.ops.end());
    CHECK(sink_.affine_enabled);
}

// VERIFY touches must reach the fast-revert counters

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Q2 compression: a VERIFY touch increments the counters the fast-revert net "
                 "reads",
                 "[touch][calibration][943]") {
    activate_at_idle();
    capture_three_points(kCompression);
    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::VERIFY);

    lv_subject_set_int(state_, 4); // kStateVerify
    lv_obj_update_layout(screen_);

    lv_obj_t* capture = lv_obj_find_by_name(screen_, "touch_capture_overlay");
    REQUIRE(capture != nullptr);
    // The surface that carried the VERIFY press handler is hidden in VERIFY (it
    // has to be, or it covers Accept), which is why the counters never moved.
    REQUIRE(lv_obj_is_hidden(capture));

    REQUIRE(helix::TouchCalibrationPanelTestAccess::verify_raw_touch_count(*panel_) == 0);

    // --- Wiring: some visible widget must still deliver VERIFY presses --------
    // The capture surface is hidden in VERIFY, so a press handler that lived only there would
    // never call report_verify_touch() and the fast-revert counters would stay at zero.
    lv_obj_t* content = lv_obj_find_by_name(screen_, "calibration_content");
    REQUIRE(content != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(content));

    CHECK(has_event_for(content, LV_EVENT_PRESSED));
    // ...and it must be clickable, or LVGL never hit-tests it in the first place.
    CHECK(lv_obj_is_clickable(content));

    // --- Counting: a delivered VERIFY press arms the fast-revert heuristic ----
    overlay_->handle_screen_touched(nullptr);
    INFO("raw=" << helix::TouchCalibrationPanelTestAccess::verify_raw_touch_count(*panel_)
                << " onscreen="
                << helix::TouchCalibrationPanelTestAccess::verify_onscreen_touch_count(*panel_));
    CHECK(helix::TouchCalibrationPanelTestAccess::verify_raw_touch_count(*panel_) == 1);

    // With no indev the reported point is (0,0) — pinned to the panel corner,
    // which is exactly what a broken matrix produces once calibrated_read_cb()
    // clamps its output. The fast-revert heuristic must therefore be armed.
    CHECK(helix::TouchCalibrationPanelTestAccess::verify_onscreen_touch_count(*panel_) == 0);
    CHECK(helix::TouchCalibrationPanelTestAccess::fast_revert_would_fire(*panel_));
}

// capture press markers must land in the space touches track in

namespace {

/// The lingering press dot create_touch_marker() drops on the top layer: the
/// 18px circle with a 2px white ring (#1082). `children_before` is the layer's
/// child count captured before the press; the ripple dropped alongside it has
/// no border, so the ring identifies the dot.
lv_obj_t* find_press_dot(uint32_t children_before) {
    lv_obj_t* layer = lv_layer_top();
    for (uint32_t i = children_before; i < lv_obj_get_child_count(layer); ++i) {
        lv_obj_t* c = lv_obj_get_child(layer, i);
        if (c != nullptr && lv_obj_get_style_border_width(c, LV_PART_MAIN) == 2) {
            return c;
        }
    }
    return nullptr;
}

/// Centre of the marker dot: create_touch_marker() positions the 18px dot at
/// (x - 9, y - 9).
lv_point_t dot_center(lv_obj_t* dot) {
    return {lv_obj_get_style_x(dot, LV_PART_MAIN) + 9, lv_obj_get_style_y(dot, LV_PART_MAIN) + 9};
}

} // namespace

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Q2 compression: a capture press marker is drawn through the pre-session "
                 "calibration",
                 "[touch][calibration][943][1082]") {
    // A digitizer that over-reports its range compresses raw capture space, so a
    // dot at the raw point lands far from its crosshair. It shows where the
    // finger lands under the mapping the session opened with. With none, the raw
    // point is the honest position.
    const bool calibrated = GENERATE(true, false);
    CAPTURE(calibrated);
    sink_.stored = helix::TouchCalibration{};
    if (calibrated) {
        sink_.stored = identity_cal();
        sink_.stored.c = 60.0f; // a pure-offset backup: raw (0,0) -> screen (60, 30)
        sink_.stored.f = 30.0f;
    }

    activate_at_idle();
    helix::ui::TouchCalibrationOverlayTestAccess::begin_session(*overlay_);
    panel_->start();
    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::POINT_1);

    const uint32_t before = lv_obj_get_child_count(lv_layer_top());
    overlay_->handle_screen_touched(nullptr); // no indev in tests: point reads (0,0)
    lv_obj_t* dot = find_press_dot(before);
    REQUIRE(dot != nullptr);

    const lv_point_t centre = dot_center(dot);
    CHECK(centre.x == (calibrated ? 60 : 0));
    CHECK(centre.y == (calibrated ? 30 : 0));
}

// VERIFY previews the solved evdev range (prestonbrown/helixscreen#1714)

namespace {

// The kernel declares Y as 0..230 on a 272-row panel: lv_evdev scales Y up and
// clamps the bottom rows, where Accept/Retry sit.
constexpr int kDeclaredMaxY = 230;

int evdev_scale(int v, int in_max, int out_max) {
    return std::max(0, std::min(v * out_max / in_max, out_max));
}

/// Capture the three targets with raw digitizer readings, `shear` px of raw x
/// per raw y, under the declared range. Reaching VERIFY fires the overlay's
/// verify-entry install.
void capture_with_raw(helix::TouchCalibrationPanel& panel, double shear) {
    panel.start();
    for (int step = 0; step < 3; ++step) {
        const helix::Point target = panel.get_target_position(step);
        const helix::Point raw{target.x + static_cast<int>(target.y * shear), target.y};
        const helix::Point touch{evdev_scale(raw.x, kMicroW - 1, kMicroW - 1),
                                 evdev_scale(raw.y, kDeclaredMaxY, kMicroH - 1)};
        for (int i = 0; i < panel.get_progress().total_samples; ++i) {
            panel.add_sample(touch, &raw);
        }
    }
}

} // namespace

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Overlay VERIFY installs the solved evdev range only with its affine",
                 "[touch][calibration][range-fit][1714]") {
    const bool refused = GENERATE(false, true);
    CAPTURE(refused);
    sink_.live = helix::LiveTouchRange{{true, false, 0, kMicroW - 1, 0, kDeclaredMaxY},
                                       helix::TouchRangeSource::Declared};
    helix::ui::TouchCalibrationOverlayTestAccess::begin_session(*overlay_);
    sink_.reject_apply = refused;

    // A crooked panel leaves a residual affine for the device to refuse.
    capture_with_raw(*panel_, refused ? 0.05 : 0.0);
    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::VERIFY);
    REQUIRE(panel_->get_range_fit().valid);

    INFO("range Y(" << sink_.live.range.min_y << ".." << sink_.live.range.max_y << ")");
    if (refused) {
        REQUIRE(panel_->get_range_fit().residual.valid);
        CHECK(sink_.live.range.max_y == kDeclaredMaxY);
        CHECK(sink_.live.source == helix::TouchRangeSource::Declared);
        CHECK(sink_.affine_enabled);
    } else {
        CHECK(std::abs(sink_.live.range.max_y - (kMicroH - 1)) <= 3);
        CHECK(sink_.live.source == helix::TouchRangeSource::Stored);
    }
}

// Screensaver: a suspend keeps the capture session

TEST_CASE_METHOD(Q2CompressionFixture,
                 "Touch calibration: a screensaver wake resumes the capture session",
                 "[touch][calibration][suspend]") {
    sink_.stored = identity_cal();
    helix::ui::TouchCalibrationOverlayTestAccess::begin_session(*overlay_);
    activate_at_idle();
    panel_->start();
    const helix::Point first = panel_->get_target_position(0);
    for (int i = 0; i < panel_->get_progress().total_samples; ++i) {
        panel_->on_press(first);
    }
    REQUIRE(panel_->get_state() == helix::TouchCalibrationPanel::State::POINT_2);
    REQUIRE_FALSE(sink_.affine_enabled);

    overlay_->on_deactivate(DeactivateReason::Suspended);
    overlay_->on_activate();

    CHECK(panel_->get_state() == helix::TouchCalibrationPanel::State::POINT_2);
    CHECK_FALSE(sink_.affine_enabled);

    // Dismissing the overlay still ends the session and re-arms touch.
    overlay_->on_deactivate(DeactivateReason::NavigateAway);
    CHECK(panel_->get_state() == helix::TouchCalibrationPanel::State::IDLE);
    CHECK(sink_.affine_enabled);
}
