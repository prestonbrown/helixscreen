// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A whole First-Layer Coach run against the mock printer: the mock echoes the
// file's strip markers as its print progresses, and the coach's Z_ADJUST sends
// move the mock's gcode offset.

#include "first_layer_coach.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_planted_gcodes.h"
#include "moonraker_client_mock.h"
#include "z_offset_utils.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix::coach;

namespace {

/// Wires a coach session to the mock the way the coach screen does: marker
/// lines and offset reports in, relative adjustments out. Callbacks only queue;
/// the test applies them between simulation steps.
struct CoachOnMock {
    MoonrakerClientMock mock{MoonrakerClientMock::PrinterType::VORON_24};
    std::vector<std::string> lines;
    std::vector<int> reports;
    /// The mock's gcode Z offset as it last reported it.
    int last_report = 0;
    std::vector<Session::Adjustment> outbox;
    Session session{[this](const Session::Adjustment& a) { outbox.push_back(a); }};

    CoachOnMock() {
        mock.register_method_callback("notify_gcode_response", "coach", [this](const json& msg) {
            if (!msg.contains("params") || !msg["params"].is_array()) {
                return;
            }
            for (const auto& p : msg["params"]) {
                if (p.is_string()) {
                    lines.push_back(p.get<std::string>());
                }
            }
        });
        mock.register_notify_update([this](const json& n) {
            if (!n.contains("params") || !n["params"].is_array() || n["params"].empty() ||
                !n["params"][0].is_object() || !n["params"][0].contains("gcode_move")) {
                return;
            }
            const json& gm = n["params"][0]["gcode_move"];
            if (gm.is_object() && gm.contains("homing_origin") && gm["homing_origin"].is_array()) {
                last_report =
                    static_cast<int>(std::lround(gm["homing_origin"][2].get<double>() * 1000.0));
                reports.push_back(last_report);
            }
        });
    }

    /// Hand the coach what arrived, then send what it asked for.
    void pump() {
        for (size_t i = 0; i < 4 && (!lines.empty() || !reports.empty() || !outbox.empty()); ++i) {
            auto l = std::move(lines);
            lines.clear();
            for (const auto& line : l) {
                session.on_gcode_response(line);
            }
            auto r = std::move(reports);
            reports.clear();
            for (int microns : r) {
                session.on_offset_reported(microns);
            }
            auto o = std::move(outbox);
            outbox.clear();
            for (const auto& a : o) {
                mock.gcode_script(
                    helix::zoffset::build_z_adjust_gcode(0, 0, a.delta_microns, true));
            }
        }
    }
};

} // namespace

TEST_CASE("a coach run on the mock steps the offset strip by strip and restores it",
          "[first_layer_coach][mock]") {
    CoachOnMock rig;
    PrintParams p;
    const auto layout = fit_strips(p);
    REQUIRE(layout);
    const std::filesystem::path dir(helix::mock::uploaded_gcode_dir());
    std::filesystem::create_directories(dir);
    const std::filesystem::path file = dir / upload_filename();
    {
        std::ofstream out(file);
        out << generate_gcode(p, *layout);
    }

    REQUIRE(rig.mock.gcode_script("SET_GCODE_OFFSET Z=0.1") == 0);
    rig.reports.clear();
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 100));
    REQUIRE(rig.mock.impl().start_print_internal(upload_filename()));
    rig.session.on_print_started();

    std::vector<int> strip_offsets; // the mock's offset as each strip began
    int strip = 0;
    for (int i = 0;
         i < 2000 && rig.mock.get_print_phase() != MoonrakerClientMock::MockPrintPhase::COMPLETE;
         ++i) {
        rig.mock.impl().step_printing(2.0);
        rig.pump();
        if (rig.session.strip() != strip) {
            strip = rig.session.strip();
            strip_offsets.push_back(rig.last_report);
        }
    }
    REQUIRE(rig.mock.get_print_phase() == MoonrakerClientMock::MockPrintPhase::COMPLETE);
    // Every strip announced itself, highest offset first, and the mock moved with it.
    CHECK(strip_offsets == std::vector<int>{100, 50, 0, -50, -100, -150});

    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    rig.session.abandon();
    rig.pump();
    CHECK(rig.last_report == 100);

    std::filesystem::remove(file);
}
