// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_eyes_internal.h"

namespace helix::ui {

using screensaver::random_below;
using screensaver::random_between;
using screensaver::random_int;
using screensaver::smoothstep01;
using screensaver::unit_random;

// ---------------------------------------------------------------------------------------------
// Behavior

float EyesSim::style_bias_x() const {
    return kEyesStyles[style_].gaze_x * side_;
}

void EyesSim::push_move(const GazeMove& m) {
    if (move_count_ < kMaxMoves) {
        moves_[move_count_++] = m;
    }
}

void EyesSim::begin_next_move() {
    const APt g = gaze_at();
    from_cross_ = cross_at();
    from_x_ = g.x;
    from_y_ = g.y;
    move_ = moves_[0];
    std::copy(moves_.begin() + 1, moves_.begin() + static_cast<std::ptrdiff_t>(move_count_),
              moves_.begin());
    move_count_--;
    if (move_.kind == MoveKind::CIRCLE) {
        move_.x = from_x_;
        move_.y = from_y_;
    }
    move_start_ms_ = now_ms_;
}

void EyesSim::start_expression(EyesExpression e, uint32_t hold_ms, uint32_t ease_ms) {
    expr_from_ = expression_delta();
    expr_to_ = e;
    expr_start_ms_ = now_ms_;
    expr_ease_ms_ = ease_ms;
    expr_end_ms_ = e == EyesExpression::NEUTRAL ? kNever : now_ms_ + ease_ms + hold_ms;
}

void EyesSim::queue_expression(EyesExpression e, uint32_t after_ms, uint32_t hold_ms) {
    queued_expr_ = e;
    queued_expr_ms_ = now_ms_ + after_ms;
    queued_hold_ms_ = hold_ms;
}

void EyesSim::start_beat(EyesBeat beat, std::minstd_rand& rng) {
    const float side = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    uint32_t length = 0;
    switch (beat) {
    case EyesBeat::WINK: {
        winking_ = true;
        wink_eye_ = static_cast<size_t>(random_below(rng, 2));
        wink_start_ms_ = now_ms_;
        push_move({0.25f * side, 0.0f, 0.0f, 80, 900, MoveKind::SACCADE, 1.0f});
        length = 1000;
        break;
    }
    case EyesBeat::ROLL:
        push_move({0.85f * side, -0.45f, 0.0f, 200, 0, MoveKind::SMOOTH, 1.0f});
        push_move({0.0f, -0.95f, 0.0f, 180, 0, MoveKind::SMOOTH, 1.0f});
        push_move({-0.85f * side, -0.45f, 0.0f, 180, 0, MoveKind::SMOOTH, 1.0f});
        push_move({-0.4f * side, 0.15f, 0.0f, 260, 1500, MoveKind::SMOOTH, 1.0f});
        queue_expression(EyesExpression::SLEEPY, 820, 1100);
        length = 2400;
        break;
    case EyesBeat::DOZE:
        dozing_ = true;
        doze_start_ms_ = now_ms_;
        push_move({0.0f, 0.2f, 0.0f, 300, kDozeMs, MoveKind::SMOOTH, 1.0f});
        length = kDozeMs + 300;
        break;
    case EyesBeat::GLARE:
        push_move({0.0f, 0.0f, 0.0f, 60, 1100, MoveKind::SACCADE, 1.0f});
        start_expression(EyesExpression::ANGRY, 1000, kGlareEaseMs);
        length = 1200;
        break;
    case EyesBeat::LOOK_AT_YOU:
        push_move({-0.9f, 0.0f, 0.0f, 90, 350, MoveKind::SACCADE, 1.0f});
        push_move({0.9f, 0.0f, 0.0f, 100, 350, MoveKind::SACCADE, 1.0f});
        push_move({0.0f, 0.0f, 0.0f, 90, 1400, MoveKind::SACCADE, 1.0f});
        queue_expression(EyesExpression::WIDEN, 980, 1000);
        length = 2400;
        break;
    case EyesBeat::NONE:
        return;
    }
    last_beat_ = beat;
    beats_++;
    // No random expression lands on top of a beat.
    next_expr_ms_ = std::max(next_expr_ms_, now_ms_ + length + 500);
}

void EyesSim::plan_behavior(std::minstd_rand& rng) {
    const float bx = style_bias_x();
    const float by = kEyesStyles[style_].gaze_y;
    // A random point of the gaze disc, pulled toward the style's bias.
    auto target = [&](float spread) {
        const float a = random_between(rng, 0.0f, kTwoPi);
        const float m = std::sqrt(unit_random(rng)) * spread;
        return APt{std::clamp(bx + m * std::cos(a) * (1.0f - 0.6f * std::fabs(bx)), -1.0f, 1.0f),
                   std::clamp(by + m * std::sin(a) * (1.0f - 0.6f * std::fabs(by)), -1.0f, 1.0f)};
    };
    auto saccade_ms = [&](APt to) {
        const APt from = moves_last_target();
        return static_cast<uint32_t>(30.0f + 40.0f * len2(to.x - from.x, to.y - from.y));
    };
    const float side = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    const int roll = random_below(rng, 100);
    if (roll >= 75) {
        // A beat: a wink, an eye roll, a doze, a glare or a look at the viewer.
        static constexpr EyesBeat kBeats[] = {
            EyesBeat::WINK,        EyesBeat::WINK,       EyesBeat::ROLL,  EyesBeat::ROLL,
            EyesBeat::DOZE,        EyesBeat::GLARE,      EyesBeat::GLARE, EyesBeat::LOOK_AT_YOU,
            EyesBeat::LOOK_AT_YOU, EyesBeat::LOOK_AT_YOU};
        start_beat(kBeats[random_below(rng, static_cast<int>(std::size(kBeats)))], rng);
    } else if (roll < 42) {
        // Look somewhere, and hold with a microsaccade or two.
        const APt t = target(0.95f);
        const uint32_t hold = static_cast<uint32_t>(random_int(rng, 500, 1800));
        const int micro = random_int(rng, 0, 2);
        const uint32_t part = hold / static_cast<uint32_t>(micro + 1);
        push_move({t.x, t.y, 0.0f, saccade_ms(t), part, MoveKind::SACCADE, 1.0f});
        for (int i = 0; i < micro; i++) {
            const float jx = random_between(rng, -0.06f, 0.06f);
            const float jy = random_between(rng, -0.06f, 0.06f);
            push_move({std::clamp(t.x + jx, -1.0f, 1.0f), std::clamp(t.y + jy, -1.0f, 1.0f), 0.0f,
                       25, part, MoveKind::SACCADE, 1.0f});
        }
    } else if (roll < 50) {
        // Rest near the middle.
        const APt t = target(0.25f);
        push_move({t.x, t.y, 0.0f, saccade_ms(t),
                   static_cast<uint32_t>(random_int(rng, 1000, 2500)), MoveKind::SACCADE, 1.0f});
    } else if (roll < 58) {
        // A slow, suspicious side-eye.
        const float y = random_between(rng, -0.15f, 0.2f);
        const auto slide = static_cast<uint32_t>(random_int(rng, 700, 1100));
        const auto hold = static_cast<uint32_t>(random_int(rng, 1200, 2000));
        push_move({side, y, 0.0f, slide, hold, MoveKind::SMOOTH, 1.0f});
        const APt back = target(0.3f);
        push_move({back.x, back.y, 0.0f, 60, 400, MoveKind::SACCADE, 1.0f});
        start_expression(EyesExpression::SQUINT, slide + hold - kExpressionEaseDefaultMs);
    } else if (roll < 65) {
        // A double-take: glance, back, glance again and stare.
        const APt a{0.95f * side, random_between(rng, -0.2f, 0.2f)};
        push_move({a.x, a.y, 0.0f, saccade_ms(a), 220, MoveKind::SACCADE, 1.0f});
        push_move({bx, by, 0.0f, 70, 320, MoveKind::SACCADE, 1.0f});
        push_move({a.x, a.y, 0.0f, 70, 1100, MoveKind::SACCADE, 1.0f});
        start_expression(EyesExpression::SURPRISE, 1500);
    } else if (roll < 73) {
        // Look around in a circle, from wherever it starts.
        const float a0 = random_between(rng, 0.0f, kTwoPi);
        const APt start{0.9f * std::cos(a0), 0.9f * std::sin(a0)};
        push_move({start.x, start.y, 0.0f, saccade_ms(start), 120, MoveKind::SACCADE, 1.0f});
        push_move({0.0f, 0.0f, 0.0f, static_cast<uint32_t>(random_int(rng, 1400, 2000)), 300,
                   MoveKind::CIRCLE, side});
    } else {
        // Cross-eyed for a beat.
        push_move({0.0f, 0.15f, 1.0f, 120, 900, MoveKind::SACCADE, 1.0f});
        const APt t = target(0.5f);
        push_move({t.x, t.y, 0.0f, 120, 600, MoveKind::SACCADE, 1.0f});
    }
}

APt EyesSim::moves_last_target() const {
    if (move_count_ > 0) {
        return {moves_[move_count_ - 1].x, moves_[move_count_ - 1].y};
    }
    return {move_.x, move_.y};
}

void EyesSim::swap_style(std::minstd_rand& rng) {
    const size_t next = eyes_next_style(rng, style_, mood_);
    // The clock moves to one of the other three corners.
    corner_ = static_cast<EyesCorner>((static_cast<int>(corner_) + 1 +
                                       random_below(rng, static_cast<int>(kEyesCornerCount) - 1)) %
                                      static_cast<int>(kEyesCornerCount));
    apply_style(next);
    side_ = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    place_pair(rng);
    swap_due_ms_ = now_ms_ + static_cast<uint64_t>(random_int(rng, kEyesSwapMinMs, kEyesSwapMaxMs));
    if (kEyesStyles[style_].rare) {
        // A rare style shows for a beat: the next blink group, as early as the rhythm allows,
        // swaps it out.
        next_group_ms_ = blink_start_ms_ +
                         static_cast<uint64_t>(random_int(rng, kEyesRareMinMs, kEyesRareMaxMs));
        swap_due_ms_ = next_group_ms_;
    }
    swaps_++;
    winking_ = false;
    dozing_ = false;
    queued_expr_ms_ = 0;
    tear_start_ms_ = kNever;
    next_tear_ms_ = now_ms_ + static_cast<uint64_t>(random_int(rng, 800, 2500));

    // The new eyes open neutral, looking along their own bias.
    expr_from_ = {};
    expr_to_ = EyesExpression::NEUTRAL;
    expr_end_ms_ = kNever;
    move_count_ = 0;
    move_ = {style_bias_x(), kEyesStyles[style_].gaze_y, 0.0f, 0, 300, MoveKind::SACCADE, 1.0f};
    from_x_ = move_.x;
    from_y_ = move_.y;
    from_cross_ = 0.0f;
    move_start_ms_ = now_ms_;
}

void EyesSim::advance_one(std::minstd_rand& rng) {
    now_ms_ += kEyesStepMs;

    // Blinks: a group of one or two, the next group 2 to 6 s after this one started. The swap
    // rides the first group due after swap_due_ms_, in the middle of its longer shut.
    if (blinking_) {
        const uint64_t t = now_ms_ - blink_start_ms_;
        const uint32_t shut = swap_blink_ ? kEyesSwapShutMs : kEyesBlinkShutMs;
        if (swap_blink_ && !swapped_ && t >= kEyesBlinkCloseMs + shut / 2) {
            swap_style(rng);
            swapped_ = true;
        }
        if (t >= kEyesBlinkCloseMs + shut + kEyesBlinkOpenMs) {
            blinking_ = false;
            if (double_pending_) {
                double_pending_ = false;
                second_blink_ = true;
                next_blink_ms_ = now_ms_ + kEyesDoubleBlinkGapMs;
            } else {
                next_blink_ms_ = next_group_ms_;
            }
        }
    }
    if (!blinking_ && now_ms_ >= next_blink_ms_) {
        blinking_ = true;
        blink_start_ms_ = now_ms_;
        swapped_ = false;
        if (second_blink_) {
            second_blink_ = false;
            swap_blink_ = false;
        } else {
            next_group_ms_ =
                now_ms_ + static_cast<uint64_t>(random_int(rng, kEyesBlinkMinMs, kEyesBlinkMaxMs));
            swap_blink_ = now_ms_ >= swap_due_ms_;
            double_pending_ = !swap_blink_ && random_below(rng, kEyesDoubleBlinkOneIn) == 0;
        }
    }

    // Beats that run on the clock end, and a teary eye sheds a tear now and then.
    if (winking_ && now_ms_ >= wink_start_ms_ + kWinkCloseMs + kWinkShutMs + kWinkOpenMs) {
        winking_ = false;
    }
    if (dozing_ && now_ms_ >= doze_start_ms_ + kDozeMs) {
        dozing_ = false;
    }
    if (kEyesStyles[style_].teary && now_ms_ >= next_tear_ms_) {
        tear_eye_ = static_cast<size_t>(random_below(rng, 2));
        tear_start_ms_ = now_ms_;
        next_tear_ms_ = now_ms_ + kTearMs + static_cast<uint64_t>(random_int(rng, 2500, 6000));
    }

    // Expressions: a beat every few seconds, then back to the style's own pose.
    if (queued_expr_ms_ != 0 && now_ms_ >= queued_expr_ms_) {
        queued_expr_ms_ = 0;
        start_expression(queued_expr_, queued_hold_ms_);
    }
    if (now_ms_ >= expr_end_ms_) {
        start_expression(EyesExpression::NEUTRAL, 0);
    }
    if (now_ms_ >= next_expr_ms_) {
        const auto e = static_cast<EyesExpression>(
            random_int(rng, 1, static_cast<int>(kEyesRandomExpressionCount) - 1));
        const auto hold = static_cast<uint32_t>(random_int(rng, 1500, 3000));
        start_expression(e, hold);
        next_expr_ms_ = now_ms_ + hold + static_cast<uint64_t>(random_int(rng, 3000, 8000));
    }

    // Gaze: the next move once this one has held.
    if (now_ms_ >= move_start_ms_ + move_.move_ms + move_.hold_ms) {
        if (move_count_ == 0) {
            plan_behavior(rng);
        }
        if (move_count_ > 0) {
            begin_next_move();
        }
    }

    // Drift, bouncing inside the range that keeps the pair on screen.
    pos_x_ += vel_x_ * (static_cast<float>(kEyesStepMs) / 1000.0f);
    pos_y_ += vel_y_ * (static_cast<float>(kEyesStepMs) / 1000.0f);
    if (pos_x_ < min_x_ || pos_x_ > max_x_) {
        vel_x_ = -vel_x_;
        pos_x_ = std::clamp(pos_x_, min_x_, max_x_);
    }
    if (pos_y_ < min_y_ || pos_y_ > max_y_) {
        vel_y_ = -vel_y_;
        pos_y_ = std::clamp(pos_y_, min_y_, max_y_);
    }
}

} // namespace helix::ui
