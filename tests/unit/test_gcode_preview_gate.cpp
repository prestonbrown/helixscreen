// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"
#include "gcode_preview_gate.h"

#include "../catch_amalgamated.hpp"

using helix::ui::decide_preview_gate;
using helix::ui::PreviewGate;
using helix::ui::PreviewGateInputs;
using helix::ui::PreviewRateEntry;

namespace {
constexpr uint64_t kMb = 1024ull * 1024ull;
constexpr double kCc1Rate = 10.0;

} // namespace

TEST_CASE("preview gate: RAM first, then the CPU budget in auto mode only",
          "[gcode][preview_gate]") {
    struct Row {
        uint64_t mb;
        double rate;
        bool printing, auto_mode, memory_safe;
        PreviewGate gate;
    };
    using G = PreviewGate;
    const Row rows[] = {
        {41, kCc1Rate, true, true, true, G::TooExpensive},
        {41, kCc1Rate, false, true, true, G::Build},
        {5, kCc1Rate, true, true, true, G::Build},
        {41, kCc1Rate, true, false, true, G::Build}, // an explicit render mode
        {1, kCc1Rate, false, true, false, G::TooLarge},
        {1, kCc1Rate, false, false, false, G::TooLarge},
        {500, 0.0, true, true, true, G::Build}, // no learned rate
    };
    for (const auto& r : rows) {
        CAPTURE(r.mb, r.rate, r.printing, r.auto_mode, r.memory_safe);
        PreviewGateInputs in;
        in.learned_rate = r.rate;
        in.printing = r.printing;
        in.auto_mode = r.auto_mode;
        in.memory_safe = r.memory_safe;
        CHECK(decide_preview_gate(r.mb * kMb, in) == r.gate);
    }
}

TEST_CASE("preview rate entry parses only a well-formed, positive rate", "[gcode][preview_gate]") {
    const PreviewRateEntry entry{9.8, "fbdev/2c/0bm/480x272/16bpp", "1.1.0 (probe)"};
    const nlohmann::json node = helix::ui::preview_rate_json(entry);
    CHECK(helix::ui::parse_preview_rate(&node) == entry);

    CHECK_FALSE(helix::ui::parse_preview_rate(nullptr).has_value());
    for (const char* bad :
         {R"({"rate": 0, "board": "b", "version": "v"})",
          R"({"rate": -3.0, "board": "b", "version": "v"})",
          R"({"rate": "9.8", "board": "b", "version": "v"})", R"({"board": "b", "version": "v"})",
          R"({"rate": 9.8, "version": "v"})", R"([1, 2])"}) {
        CAPTURE(bad);
        const nlohmann::json node2 = nlohmann::json::parse(bad, nullptr, false);
        CHECK_FALSE(helix::ui::parse_preview_rate(&node2).has_value());
    }
}

TEST_CASE("learned rates count only on the board and version that measured them",
          "[gcode][preview_gate]") {
    // The 3D render rate is stored apart from the index rate, under the same key shape.
    helix::Config* config = helix::Config::get_instance();
    helix::ui::save_rate(*config, helix::ui::kRenderRatePath, {1500.0, "board-a", "version-a"});
    helix::ui::save_preview_rate(*config, {9.8, "board-a", "version-a"});

    CHECK(helix::ui::learned_rate(*config, helix::ui::kRenderRatePath, "board-a", "version-a") ==
          1500.0);
    CHECK(helix::ui::learned_rate(*config, helix::ui::kRenderRatePath, "board-b", "version-a") ==
          0.0);
    CHECK(helix::ui::learned_preview_rate(*config, "board-a", "version-a") == 9.8);
    CHECK(helix::ui::learned_preview_rate(*config, "board-b", "version-a") == 0.0);
    CHECK(helix::ui::learned_preview_rate(*config, "board-a", "version-b") == 0.0);

    config->get_json("/display").erase("gcode_3d_rate");
    config->get_json("/display").erase("gcode_preview_rate");
    CHECK(helix::ui::learned_preview_rate(*config, "board-a", "version-a") == 0.0);
}

TEST_CASE("decide_rate_record: idle rates are stored, print-time rates kept for the session",
          "[gcode][preview_gate]") {
    using helix::ui::decide_rate_record;
    using helix::ui::RateRecord;
    CHECK(decide_rate_record(10.0, true, /*printing=*/false, 0.0) == RateRecord::Persist);
    CHECK(decide_rate_record(10.0, true, /*printing=*/true, 0.0) == RateRecord::SessionOnly);
    // Same board saying the same thing: no config write.
    CHECK(decide_rate_record(10.5, true, false, 10.0) == RateRecord::SessionOnly);
    CHECK(decide_rate_record(9.5, true, false, 10.0) == RateRecord::SessionOnly);
    // A real change is stored.
    CHECK(decide_rate_record(12.0, true, false, 10.0) == RateRecord::Persist);
    CHECK(decide_rate_record(8.0, true, false, 10.0) == RateRecord::Persist);
    // Nothing to keep.
    CHECK(decide_rate_record(0.0, true, false, 0.0) == RateRecord::Ignore);
    CHECK(decide_rate_record(10.0, /*board_known=*/false, false, 0.0) == RateRecord::Ignore);
}
