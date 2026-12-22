// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_render_memory.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::gcode::RenderMemoryReport;

TEST_CASE("RenderMemoryReport adds up its line items and prints every one",
          "[gcode_render_memory]") {
    RenderMemoryReport empty;
    CHECK(empty.total() == 0);
    CHECK(empty.format() == "0 KB total");

    RenderMemoryReport r;
    r.add("tiny", 1);
    r.add("ssao_cache", 0);                                      // recorded, not dropped
    r.add_buffer("ghost_raw", /*allocated=*/false, 400, 400, 4); // counts nothing
    r.add_buffer("solid_cache", true, 377, 287, 4);
    r.add_buffer("huge", true, 4096, 4096, 4); // must multiply in size_t, not int
    REQUIRE(r.items().size() == 5);
    CHECK(std::string(r.items()[0].name) == "tiny"); // order of adding
    CHECK(r.total() == 1 + 377u * 287u * 4u + static_cast<size_t>(4096) * 4096 * 4);

    // Names compare as text: a literal in another translation unit is another pointer.
    CHECK(r.bytes_for((std::string("solid") + "_cache").c_str()) == 377u * 287u * 4u);
    CHECK(r.bytes_for("nope") == 0);

    const std::string out = r.format();
    INFO(out);
    CHECK(out.find("tiny 1") != std::string::npos); // rounds up: allocated is never 0
    CHECK(out.find("ssao_cache 0") != std::string::npos);
    CHECK(out.find("KB total") != std::string::npos);
}

TEST_CASE("RenderMemoryReport prints kilobytes rounded up", "[gcode_render_memory]") {
    RenderMemoryReport r;
    r.add("tiny", 1);
    CHECK(r.format().find("1 KB total") != std::string::npos);
    r.add("solid_cache", 434 * 1024 * 4 - 1);
    CHECK(r.format().find("1736 KB total") != std::string::npos);
}
