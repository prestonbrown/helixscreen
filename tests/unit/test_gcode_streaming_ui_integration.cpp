// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_layer_renderer.h"
#include "gcode_streaming_controller.h"

#include <cstdio>
#include <fstream>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::gcode;

namespace {

class TempGCodeFile {
  public:
    explicit TempGCodeFile(const std::string& content) {
        char temp_path[] = "/tmp/gcode_ui_test_XXXXXX";
        int fd = mkstemp(temp_path);
        if (fd == -1) {
            throw std::runtime_error("Failed to create temp file");
        }
        close(fd);
        path_ = temp_path;

        std::ofstream out(path_);
        out << content;
        out.close();
    }

    ~TempGCodeFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

// 4 layers: Z=0.3, 0.5, 0.7, 0.9
const std::string kMultiLayerGcode = R"(
G28
G1 Z0.3 F1000
G1 X10 Y10 E1 F1500
G1 X20 Y10 E2
G1 X20 Y20 E3

G1 Z0.5 F1000
G1 X10 Y10 E4
G1 X20 Y10 E5
G1 X20 Y20 E6

G1 Z0.7 F1000
G1 X15 Y15 E7
G1 X25 Y15 E8

G1 Z0.9 F1000
G1 X10 Y10 E9
G1 X20 Y20 E10
)";

} // namespace

TEST_CASE("GCodeLayerRenderer switches from a parsed file to streaming and back",
          "[gcode][streaming][renderer]") {
    TempGCodeFile temp_file(kMultiLayerGcode);
    GCodeLayerRenderer renderer;
    CHECK_FALSE(renderer.is_streaming());
    CHECK(renderer.get_gcode() == nullptr);
    CHECK(renderer.get_streaming_controller() == nullptr);
    CHECK(renderer.get_layer_count() == 0);

    GCodeStreamingController controller;
    REQUIRE(controller.open_file(temp_file.path()));
    renderer.set_streaming_controller(&controller);
    REQUIRE(renderer.is_streaming());
    CHECK(renderer.get_streaming_controller() == &controller);
    CHECK(renderer.get_gcode() == nullptr);
    REQUIRE(renderer.get_layer_count() == 4);
    CHECK(controller.get_layer_count() == 4);

    renderer.set_current_layer(100);
    CHECK(renderer.get_current_layer() == 3);
    renderer.set_current_layer(-5);
    CHECK(renderer.get_current_layer() == 0);
    renderer.set_current_layer(1);
    CHECK(renderer.get_current_layer() == 1);

    const auto info = renderer.get_layer_info(); // loads the layer from the controller
    CHECK(info.layer_number == 1);
    CHECK(info.z_height == Catch::Approx(0.5f).epsilon(0.1));
    CHECK(info.segment_count > 0);

    GCodeParser parser;
    std::ifstream file(temp_file.path());
    std::string line;
    while (std::getline(file, line)) {
        parser.parse_line(line);
    }
    const auto gcode = parser.finalize();
    renderer.set_gcode(&gcode);
    CHECK_FALSE(renderer.is_streaming());
    CHECK(renderer.get_gcode() == &gcode);
    CHECK(renderer.get_streaming_controller() == nullptr);
}
