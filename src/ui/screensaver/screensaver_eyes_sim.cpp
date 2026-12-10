// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_eyes_internal.h"
#include "screensaver_pixel_writer.h"

#include <cstdlib>
#include <cstring>

namespace helix::ui {

using screensaver::random_below;
using screensaver::random_between;
using screensaver::random_int;
using screensaver::smoothstep01;
using screensaver::unit_random;

void EyesSim::init(const FrameTarget& frame, std::minstd_rand& rng, size_t level) {
    w_ = static_cast<int32_t>(frame.w);
    h_ = static_cast<int32_t>(frame.h);
    level_ = std::min(level, kEyesLevelCount - 1);
    pending_level_ = level_;
    now_ms_ = 0;
    steps_.reset();
    full_ = true;
    swaps_ = 0;

    // One field holds every style's shape, so a swap allocates nothing.
    size_t most = 0;
    size_t widest = 0;
    size_t tallest = 0;
    for (const EyesStyle& s : kEyesStyles) {
        const float r = eyes_scale(s, w_, h_);
        const float ow = eyes_outline_px(r);
        const auto fw = static_cast<size_t>(std::ceil(s.rx * r + ow * 0.5f + 2.0f));
        const auto fh = static_cast<size_t>(std::ceil(s.ry * r + ow * 0.5f + 2.0f));
        most = std::max(most, 4 * fw * fh);
        widest = std::max(widest, 2 * fw);
        tallest = std::max(tallest, 2 * fh);
    }
    field_.reserve(most);
    field_rows_.reserve(tallest);
    lid_cols_.reserve(widest);

    corner_ = static_cast<EyesCorner>(random_below(rng, static_cast<int>(kEyesCornerCount)));
    apply_style(eyes_next_style(rng, kEyesStyleCount, mood_));
    side_ = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    place_pair(rng);
    swap_due_ms_ = static_cast<uint64_t>(random_int(rng, kEyesSwapMinMs, kEyesSwapMaxMs));

    blinking_ = false;
    swap_blink_ = false;
    swapped_ = false;
    double_pending_ = false;
    second_blink_ = false;
    next_blink_ms_ = static_cast<uint64_t>(random_int(rng, 800, 3000));
    next_group_ms_ = next_blink_ms_;

    expr_from_ = {};
    expr_to_ = EyesExpression::NEUTRAL;
    expr_start_ms_ = 0;
    expr_end_ms_ = kNever;
    expr_ease_ms_ = kExpressionEaseDefaultMs;
    queued_expr_ms_ = 0;
    next_expr_ms_ = static_cast<uint64_t>(random_int(rng, 3000, 7000));
    winking_ = false;
    dozing_ = false;
    beats_ = 0;
    last_beat_ = EyesBeat::NONE;
    tear_start_ms_ = kNever;
    next_tear_ms_ = static_cast<uint64_t>(random_int(rng, 800, 2500));

    move_count_ = 0;
    move_ = {style_bias_x(), kEyesStyles[style_].gaze_y, 0.0f, 0, 400, MoveKind::SACCADE, 1.0f};
    from_x_ = move_.x;
    from_y_ = move_.y;
    from_cross_ = 0.0f;
    move_start_ms_ = 0;
    drawn_ = Drawn{};
}

void EyesSim::apply_style(size_t style) {
    style_ = style;
    const EyesStyle& s = kEyesStyles[style_];
    r_ = eyes_scale(s, w_, h_);
    const float ow = eyes_outline_px(r_);
    fw_ = static_cast<int32_t>(std::ceil(s.rx * r_ + ow * 0.5f + 2.0f));
    fh_ = static_cast<int32_t>(std::ceil(s.ry * r_ + ow * 0.5f + 2.0f));
    ex_ = fw_;
    et_ = static_cast<int32_t>(std::ceil((s.ry + room_above(s)) * r_ + ow * 0.5f + 2.0f));
    eb_ = fh_ + static_cast<int32_t>(std::ceil(room_below(s) * r_));
    half_sep_ = static_cast<int32_t>(std::lround(s.sep * r_ * 0.5f));
    min_x_ = static_cast<float>(half_sep_ + ex_);
    max_x_ = static_cast<float>(w_ - half_sep_ - ex_);
    min_y_ = static_cast<float>(et_);
    max_y_ = static_cast<float>(h_ - eb_);
    if (min_x_ > max_x_) {
        min_x_ = max_x_ = static_cast<float>(w_ / 2);
    }
    // The pair keeps out of the clock's band, top or bottom; a frame too short for both gives
    // up the far edge rather than the clock.
    const DirtyRect clock = clock_box();
    const float gap = kEyesClockGapShare * static_cast<float>(std::min(w_, h_));
    const bool clock_top =
        clock_corner() == EyesCorner::TOP_LEFT || clock_corner() == EyesCorner::TOP_RIGHT;
    if (clock_top) {
        min_y_ = std::max(min_y_, static_cast<float>(clock.y2 + 1 + et_) + gap);
        max_y_ = std::max(max_y_, min_y_);
    } else {
        max_y_ = std::min(max_y_, static_cast<float>(clock.y1 - eb_) - gap);
        min_y_ = std::min(min_y_, max_y_);
    }

    // Where the shape's top edge is under each lash, found down the column from above.
    for (int i = 0; i < 3; i++) {
        const float x = static_cast<float>(i - 1) * 0.5f * s.rx * r_;
        float lo = -2.0f * s.ry * r_ - 2.0f;
        float hi = 0.0f;
        for (int k = 0; k < 16; k++) {
            const float mid = 0.5f * (lo + hi);
            if (eye_shape_distance(s, r_, x, mid) > 0.0f) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        lash_top_[static_cast<size_t>(i)] = hi;
    }
    build_field();
}

void EyesSim::build_field() {
    const EyesStyle& s = kEyesStyles[style_];
    const int32_t fw2 = 2 * fw_;
    const int32_t fh2 = 2 * fh_;
    field_.assign(static_cast<size_t>(fw2) * static_cast<size_t>(fh2), 0);
    for (int32_t j = 0; j < fh2; j++) {
        const float y = static_cast<float>(j - fh_) + 0.5f;
        for (int32_t i = 0; i < fw2; i++) {
            const float x = static_cast<float>(i - fw_) + 0.5f;
            const float d = eye_shape_distance(s, r_, x, y) * kFieldUnit;
            field_[static_cast<size_t>(j) * static_cast<size_t>(fw2) + static_cast<size_t>(i)] =
                static_cast<int8_t>(std::clamp(std::lround(d), -127L, 127L));
        }
    }

    // Past these distances the outline's antialiased edge, and so everything clipped to the
    // shape, has no coverage: outside the reach, and inside the hollow.
    const float reach = eyes_outline_px(r_) * 0.5f + 0.5f;
    field_rows_.assign(static_cast<size_t>(fh2), FieldRow{});
    for (int32_t j = 0; j < fh2; j++) {
        const int8_t* row = &field_[static_cast<size_t>(j) * static_cast<size_t>(fw2)];
        const auto at = [&](int32_t i) { return static_cast<float>(row[i]) / kFieldUnit; };
        FieldRow& fr = field_rows_[static_cast<size_t>(j)];
        for (int32_t i = 0; i < fw2; i++) {
            if (at(i) < reach) {
                fr.out_lo = fr.out_hi < fr.out_lo ? i : fr.out_lo;
                fr.out_hi = i;
            }
        }
        int32_t lo = 0;
        while (lo < fw2 && at(lo) > -reach) {
            lo++;
        }
        int32_t hi = fw2 - 1;
        while (hi >= lo && at(hi) > -reach) {
            hi--;
        }
        // The hollow is one run only where every pixel of it is that deep inside.
        bool solid = lo <= hi;
        for (int32_t i = lo; solid && i <= hi; i++) {
            solid = at(i) <= -reach;
        }
        if (solid) {
            fr.in_lo = lo;
            fr.in_hi = hi;
        }
    }
}

void EyesSim::place_pair(std::minstd_rand& rng) {
    pos_x_ = random_between(rng, min_x_, max_x_);
    pos_y_ = random_between(rng, min_y_, max_y_);
    rest_x_ = pos_x_;
    rest_y_ = pos_y_;
    const float heading = random_between(rng, 0.0f, kTwoPi);
    const float speed = kEyesDriftPerS * r_;
    vel_x_ = speed * std::cos(heading);
    vel_y_ = speed * std::sin(heading);
}

void EyesSim::request_level(size_t level) {
    pending_level_ = std::min(level, kEyesLevelCount - 1);
}

size_t EyesSim::heap_bytes() const {
    return field_.capacity() * sizeof(int8_t) + field_rows_.capacity() * sizeof(FieldRow) +
           lid_cols_.capacity() * sizeof(LidColumn);
}

void EyesSim::clear() {
    *this = EyesSim{};
}

// ---------------------------------------------------------------------------------------------
// Reading the state

float EyesSim::blink_closure() const {
    if (!blinking_) {
        return 0.0f;
    }
    const auto t = static_cast<float>(now_ms_ - blink_start_ms_);
    const auto close = static_cast<float>(kEyesBlinkCloseMs);
    const auto shut = static_cast<float>(swap_blink_ ? kEyesSwapShutMs : kEyesBlinkShutMs);
    const auto open = static_cast<float>(kEyesBlinkOpenMs);
    if (t < close) {
        return smoothstep01(t / close);
    }
    if (t <= close + shut) {
        return 1.0f;
    }
    return 1.0f - smoothstep01(std::min((t - close - shut) / open, 1.0f));
}

float EyesSim::blink_closure(size_t eye) const {
    float c = blink_closure();
    if (winking_ && eye == wink_eye_) {
        const auto t = static_cast<float>(now_ms_ - wink_start_ms_);
        const auto close = static_cast<float>(kWinkCloseMs);
        const auto shut = static_cast<float>(kWinkShutMs);
        float w = 0.0f;
        if (t < close) {
            w = smoothstep01(t / close);
        } else if (t <= close + shut) {
            w = 1.0f;
        } else {
            w = 1.0f - smoothstep01(std::min((t - close - shut) / kWinkOpenMs, 1.0f));
        }
        c = std::max(c, w);
    }
    if (dozing_) {
        // The doze ends on a full blink.
        const uint64_t blink_at = doze_start_ms_ + kDozeMs - kDozeBlinkMs;
        if (now_ms_ >= blink_at) {
            const float p = static_cast<float>(now_ms_ - blink_at) / kDozeBlinkMs;
            c = std::max(c, 1.0f - std::fabs(2.0f * p - 1.0f));
        }
    }
    return c;
}

float EyesSim::doze_at() const {
    if (!dozing_) {
        return 0.0f;
    }
    const auto t = static_cast<float>(now_ms_ - doze_start_ms_);
    const auto droop = static_cast<float>(kDozeDroopMs);
    const auto snap = static_cast<float>(kDozeSnapMs);
    const auto droop2 = static_cast<float>(kDozeDroop2Ms);
    if (t < droop) {
        return 0.75f * smoothstep01(t / droop);
    }
    if (t < droop + snap) {
        return 0.75f * (1.0f - (t - droop) / snap);
    }
    if (t < droop + snap + droop2) {
        return 0.7f * smoothstep01((t - droop - snap) / droop2);
    }
    return 0.7f;
}

float EyesSim::tear_at(size_t eye) const {
    if (!kEyesStyles[style_].teary || eye != tear_eye_ || now_ms_ < tear_start_ms_ ||
        now_ms_ >= tear_start_ms_ + kTearMs) {
        return 0.0f;
    }
    // Never exactly 0 while it rolls: 0 means no tear.
    return std::max(static_cast<float>(now_ms_ - tear_start_ms_) / kTearMs, 0.001f);
}

float EyesSim::wobble_at() const {
    if (!kEyesStyles[style_].teary) {
        return 0.0f;
    }
    const float p = static_cast<float>(now_ms_ % kWobbleMs) / kWobbleMs;
    return kWobbleDepth * (0.5f + 0.5f * std::sin(kTwoPi * p));
}

APt EyesSim::gaze_at() const {
    const auto t = static_cast<float>(now_ms_ - move_start_ms_);
    if (move_.move_ms == 0 || t >= static_cast<float>(move_.move_ms)) {
        return {move_.x, move_.y};
    }
    const float p = t / static_cast<float>(move_.move_ms);
    switch (move_.kind) {
    case MoveKind::CIRCLE: {
        const float rad = len2(from_x_, from_y_);
        const float a = std::atan2(from_y_, from_x_) + move_.turn * kTwoPi * smoothstep01(p);
        return {rad * std::cos(a), rad * std::sin(a)};
    }
    case MoveKind::SMOOTH: {
        const float e = smoothstep01(p);
        return {lerpf(from_x_, move_.x, e), lerpf(from_y_, move_.y, e)};
    }
    case MoveKind::SACCADE:
    default: {
        const float q = 1.0f - p;
        const float e = 1.0f - q * q * q;
        return {lerpf(from_x_, move_.x, e), lerpf(from_y_, move_.y, e)};
    }
    }
}

float EyesSim::cross_at() const {
    const auto t = static_cast<float>(now_ms_ - move_start_ms_);
    if (move_.move_ms == 0 || t >= static_cast<float>(move_.move_ms)) {
        return move_.cross;
    }
    return lerpf(from_cross_, move_.cross, smoothstep01(t / static_cast<float>(move_.move_ms)));
}

EyesPose EyesSim::expression_delta() const {
    const float t = std::min(
        static_cast<float>(now_ms_ - expr_start_ms_) / static_cast<float>(expr_ease_ms_), 1.0f);
    return lerp_pose(expr_from_, kExpressionPoses[static_cast<size_t>(expr_to_)], smoothstep01(t));
}

EyesPose EyesSim::pose_of(size_t eye) const {
    const EyesStyle& s = kEyesStyles[style_];
    const EyesPose d = expression_delta();
    EyesPose p = s.pose;
    if (eye == 1) {
        p.upper += s.right_upper;
        p.brow_raise += s.right_brow;
    }
    const bool moving = kEyesLevels[level_].moving;
    return {std::min(std::clamp(p.upper + d.upper, 0.0f, 0.85f) + doze_at(), 0.92f),
            std::clamp(p.lower + d.lower + (moving ? wobble_at() : 0.0f), 0.0f, 0.7f),
            std::clamp(p.slant + d.slant, -0.6f, 0.6f),
            std::clamp(p.brow_raise + d.brow_raise, -0.5f, 1.0f),
            std::clamp(p.brow_tilt + d.brow_tilt, -1.2f, 1.2f)};
}

EyesSim::Drawn EyesSim::drawn_now() const {
    const EyesLevel& lv = kEyesLevels[level_];
    const EyesStyle& s = kEyesStyles[style_];
    Drawn d;
    d.style = style_;
    d.px = static_cast<int32_t>(std::lround(lv.moving ? pos_x_ : rest_x_));
    d.py = static_cast<int32_t>(std::lround(lv.moving ? pos_y_ : rest_y_));
    const APt g = lv.moving ? gaze_at() : APt{style_bias_x(), s.gaze_y};
    const float cross = lv.moving ? cross_at() : 0.0f;
    const float reach = gaze_reach_px(s, r_) + 2.0f;
    d.pupil_ms = s.pupil_kind == EyesPupil::SPIRAL && lv.moving ? now_ms_ : 0;
    for (size_t e = 0; e < 2; e++) {
        const float inward = e == 0 ? 1.0f : -1.0f;
        const APt off = eyes_pupil_offset(s, r_, g.x + inward * cross * kCrossReach, g.y);
        const APt c = center_of(d, e);
        d.eyes[e].pupil = {c.x + off.x, c.y + off.y};
        d.eyes[e].pose = pose_of(e);
        d.eyes[e].blink = blink_closure(e);
        d.eyes[e].tear = tear_at(e);
        d.eye_box[e] = {static_cast<int32_t>(c.x) - ex_, static_cast<int32_t>(c.y) - et_,
                        static_cast<int32_t>(c.x) + ex_ - 1, static_cast<int32_t>(c.y) + eb_ - 1};
        d.iris_box[e] =
            intersect(box_round(d.eyes[e].pupil.x, d.eyes[e].pupil.y, reach, reach), d.eye_box[e]);
    }
    d.clock = clock_box();
    return d;
}

APt EyesSim::center_of(const Drawn& d, size_t eye) const {
    const int32_t cx = eye == 0 ? d.px - half_sep_ : d.px + half_sep_;
    return {static_cast<float>(cx), static_cast<float>(d.py)};
}

DirtyRect EyesSim::eye_box(size_t eye) const {
    return drawn_now().eye_box[eye];
}

DirtyRect EyesSim::pair_box() const {
    const Drawn d = drawn_now();
    DirtyRect box = d.eye_box[0];
    box.add(d.eye_box[1]);
    return box;
}

APt EyesSim::eye_center(size_t eye) const {
    return center_of(drawn_now(), eye);
}

APt EyesSim::pupil_center(size_t eye) const {
    return drawn_now().eyes[eye].pupil;
}

// ---------------------------------------------------------------------------------------------
// Drawing

void EyesSim::step(uint32_t dt_ms, FrameTarget& frame, std::minstd_rand& rng,
                   std::vector<DirtyRect>& dirty) {
    dirty.clear();
    if (field_.empty()) {
        return;
    }
    if (pending_level_ != level_) {
        level_ = pending_level_;
        full_ = true;
    }
    advance(dt_ms, rng);

    const Drawn now = drawn_now();
    // Pixels the pair moved by shifting what was drawn: reported, not repainted.
    DirtyRect shifted;
    const auto look_changes = [&](const Drawn& was) {
        for (size_t e = 0; e < 2; e++) {
            add_look_dirty(was, now, e, dirty);
        }
        join_overlapping(dirty);
    };
    if (full_) {
        full_ = false;
        dirty.push_back(DirtyRect::whole(w_, h_));
    } else if (now.style == drawn_.style && (now.px != drawn_.px || now.py != drawn_.py) &&
               shift_pair(frame, now, shifted)) {
        // The drifting pair moves its pixels; only what changed in its look is drawn again.
        look_changes(moved_by(drawn_, now.px - drawn_.px, now.py - drawn_.py));
    } else if (now.style != drawn_.style || now.px != drawn_.px || now.py != drawn_.py) {
        for (size_t e = 0; e < 2; e++) {
            dirty.push_back(drawn_.eye_box[e]);
            dirty.push_back(now.eye_box[e]);
        }
        if (!(now.clock == drawn_.clock)) {
            dirty.push_back(drawn_.clock);
            dirty.push_back(now.clock);
        }
    } else {
        look_changes(drawn_);
    }
    dirty.erase(
        std::remove_if(dirty.begin(), dirty.end(), [](const DirtyRect& r) { return r.empty(); }),
        dirty.end());
    merge_dirty_areas(dirty, kMaxDirtyAreas);
    for (DirtyRect& box : dirty) {
        box = box.clipped(w_, h_);
        paint(frame, box, now);
    }
    if (!shifted.empty()) {
        dirty.push_back(shifted);
        join_overlapping(dirty);
    }
    dirty.erase(
        std::remove_if(dirty.begin(), dirty.end(), [](const DirtyRect& r) { return r.empty(); }),
        dirty.end());
    drawn_ = now;
}

EyesSim::Drawn EyesSim::moved_by(const Drawn& d, int32_t dx, int32_t dy) {
    const auto move = [dx, dy](DirtyRect r) {
        return r.empty() ? r : DirtyRect{r.x1 + dx, r.y1 + dy, r.x2 + dx, r.y2 + dy};
    };
    Drawn m = d;
    m.px += dx;
    m.py += dy;
    for (size_t e = 0; e < 2; e++) {
        m.eye_box[e] = move(d.eye_box[e]);
        m.iris_box[e] = move(d.iris_box[e]);
        m.eyes[e].pupil.x += static_cast<float>(dx);
        m.eyes[e].pupil.y += static_cast<float>(dy);
    }
    return m;
}

bool EyesSim::shift_pair(FrameTarget& frame, const Drawn& now, DirtyRect& shifted) const {
    const int32_t dx = now.px - drawn_.px;
    const int32_t dy = now.py - drawn_.py;
    if (std::abs(dx) > kMaxShiftPx || std::abs(dy) > kMaxShiftPx) {
        return false;
    }
    // A 16 bpp frame is dithered by each pixel's place on screen (kBayer4x4), so moved pixels
    // keep their pattern only for a step that is a whole number of its 4 px tiles.
    if (frame.format == PixelFormat::RGB565 && (dx % 4 != 0 || dy % 4 != 0)) {
        return false;
    }
    DirtyRect from = drawn_.eye_box[0];
    from.add(drawn_.eye_box[1]);
    DirtyRect to = now.eye_box[0];
    to.add(now.eye_box[1]);
    // The pair moves whole, inside the frame, or is painted again.
    if (!(to == DirtyRect{from.x1 + dx, from.y1 + dy, from.x2 + dx, from.y2 + dy}) ||
        !(from.clipped(w_, h_) == from) || !(to.clipped(w_, h_) == to)) {
        return false;
    }
    const size_t bpp = pixel_bytes(frame.format);
    const auto at = [&](int32_t x, int32_t y) {
        return frame.data + static_cast<size_t>(y) * frame.stride + static_cast<size_t>(x) * bpp;
    };
    const size_t row_bytes = static_cast<size_t>(from.x2 - from.x1 + 1) * bpp;
    const int32_t rows = from.y2 - from.y1 + 1;
    // Rows go in the order that reads each source row before it is written over.
    for (int32_t k = 0; k < rows; k++) {
        const int32_t y = dy > 0 ? from.y2 - k : from.y1 + k;
        std::memmove(at(from.x1 + dx, y + dy), at(from.x1, y), row_bytes);
    }
    // What the pair left behind is background.
    PixelWriter bg(frame);
    if (dy > 0) {
        bg.fill_rect({from.x1, from.y1, from.x2, from.y1 + dy - 1}, kBackground);
    } else if (dy < 0) {
        bg.fill_rect({from.x1, from.y2 + dy + 1, from.x2, from.y2}, kBackground);
    }
    if (dx > 0) {
        bg.fill_rect({from.x1, from.y1, from.x1 + dx - 1, from.y2}, kBackground);
    } else if (dx < 0) {
        bg.fill_rect({from.x2 + dx + 1, from.y1, from.x2, from.y2}, kBackground);
    }
    shifted = from;
    shifted.add(to);
    return true;
}

void EyesSim::join_overlapping(std::vector<DirtyRect>& dirty) {
    dirty.erase(
        std::remove_if(dirty.begin(), dirty.end(), [](const DirtyRect& r) { return r.empty(); }),
        dirty.end());
    // A grown box may meet one already passed, so each join starts the search again.
    bool joined = true;
    while (joined) {
        joined = false;
        for (size_t i = 0; i < dirty.size() && !joined; i++) {
            for (size_t j = i + 1; j < dirty.size(); j++) {
                if (dirty[i].intersects(dirty[j])) {
                    dirty[i].add(dirty[j]);
                    dirty.erase(dirty.begin() + static_cast<std::ptrdiff_t>(j));
                    joined = true;
                    break;
                }
            }
        }
    }
}

void EyesSim::restore(FrameTarget& frame, const DirtyRect& box,
                      std::vector<DirtyRect>& dirty) const {
    const DirtyRect clip = box.clipped(w_, h_);
    if (clip.empty() || field_.empty()) {
        return;
    }
    paint(frame, clip, drawn_);
    dirty.push_back(clip);
}

void EyesSim::advance(uint32_t dt_ms, std::minstd_rand& rng) {
    const uint32_t steps = steps_.steps_due(dt_ms, kEyesStepMs, kMaxStepsPerFrame);
    for (uint32_t i = 0; i < steps; i++) {
        advance_one(rng);
    }
}

} // namespace helix::ui
