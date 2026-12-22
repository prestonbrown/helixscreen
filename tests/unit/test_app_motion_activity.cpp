// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_motion_activity.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AppMotionActivity;
using std::chrono::duration_cast;
using std::chrono::milliseconds;

namespace {
enum class Op { Sent, Done, StillActive, Busy, Owns };
struct Step {
    Op op;
    int at; // ms from the start
    int episode = 0;
    bool expect = false;
};
Step sent(int at) {
    return {Op::Sent, at};
}
Step done(int at) {
    return {Op::Done, at};
}
Step busy(int at, bool expect) {
    return {Op::Busy, at, 0, expect};
}
Step owns(int episode, int at, bool expect) {
    return {Op::Owns, at, episode, expect};
}
constexpr int kLapse =
    static_cast<int>(duration_cast<milliseconds>(AppMotionActivity::kMaxSelfBusy).count());
} // namespace

TEST_CASE("AppMotionActivity: which busy episodes are the app's own",
          "[motion][busy_guard][1108][homing]") {
    struct Row {
        const char* name;
        std::vector<Step> steps;
    };
    const Row rows[] = {
        {"idle by default", {busy(0, false)}},
        {"grace after the ack",
         {sent(0), done(0), busy(500, true), busy(1999, true), busy(2001, false)}},
        {"overlapping sends stay active until the last ack",
         {sent(0), sent(0), done(0), busy(3600000, true), done(3600000), busy(7200000, false)}},
        {"an unbalanced ack clamps at zero",
         {done(0), busy(3000, false), sent(0), busy(3600000, true)}},
        {"a long move keeps its episode past the grace",
         {sent(0), done(20), busy(5000, false), owns(30, 5000, true)}},
        {"an episode that began without a send",
         {owns(0, 1000, false), sent(0), done(0), owns(10000, 11000, false)}},
        {"ownership is capped", {sent(0), done(0), owns(0, 29000, true), owns(0, 31000, false)}},
        {"a later send never adopts someone else's episode",
         {sent(0), done(0), owns(10000, 11000, false), sent(12000), done(12000),
          owns(10000, 15000, false)}},
        {"follow-up sends keep an episode the app started",
         {sent(0), done(0), owns(30, 4000, true), sent(4000), done(4000), owns(30, 8000, true)}},
        // #1108: a bed mesh started elsewhere at 0; the jog queues behind it, unacked.
        {"a jog into an external episode before it settles",
         {sent(500), owns(0, 1000, false), owns(0, 3000, false)}},
        {"a jog that stops acking disowns the episode for good",
         {sent(0), done(10), owns(30, 2000, true), sent(2500), owns(30, 3000, true),
          owns(30, 5000, false), done(6000), owns(30, 6100, false)}},
        {"a jog that acked late was behind someone else's command",
         {sent(0), done(3000), owns(100, 3100, false)}},
        {"keeping an episode alive adopts no new one",
         {{Op::StillActive, 0}, owns(500, 1500, false)}},
        {"an owned episode lapses kMaxSelfBusy after the last ack, not the send",
         {sent(0), done(1500), owns(30, 1500 + kLapse - 100, true),
          owns(30, 1500 + kLapse + 100, false)}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AppMotionActivity a;
        const auto t0 = AppMotionActivity::clock::now();
        for (const Step& step : row.steps) {
            CAPTURE(step.at, step.episode);
            const auto at = t0 + milliseconds(step.at);
            switch (step.op) {
            case Op::Sent:
                a.note_sent(at);
                break;
            case Op::Done:
                a.note_done(at);
                break;
            case Op::StillActive:
                a.note_still_active(at);
                break;
            case Op::Busy:
                CHECK(a.recently_active(at) == step.expect);
                break;
            case Op::Owns:
                CHECK(a.owns_busy_episode(t0 + milliseconds(step.episode), at) == step.expect);
                break;
            }
        }
    }
}
