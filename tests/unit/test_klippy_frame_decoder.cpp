// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "klippy_frame_decoder.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

// TEST_MIRROR_OK: collect() gathers decoder output; it shares only its name with Diagnostics
// collect()
std::vector<std::string> collect(helix::KlippyFrameDecoder& d, const std::string& chunk) {
    std::vector<std::string> out;
    d.feed(chunk.data(), chunk.size(), [&out](std::string_view f) { out.emplace_back(f); });
    return out;
}

} // namespace

TEST_CASE("decoder yields the same frames wherever the byte stream is cut", "[belt][decoder]") {
    // An empty frame is dropped, and a partial frame after a whole one is kept.
    const std::string stream = std::string("ack") + '\x03' + '\x03' + "{\"abc\":123}" + '\x03' +
                               "one" + '\x03' + "tail" + '\x03';
    const std::vector<std::string> frames = {"ack", "{\"abc\":123}", "one", "tail"};
    for (size_t cut = 0; cut <= stream.size(); ++cut) {
        CAPTURE(cut);
        helix::KlippyFrameDecoder d;
        std::vector<std::string> got = collect(d, stream.substr(0, cut));
        for (auto& f : collect(d, stream.substr(cut)))
            got.push_back(f);
        CHECK(got == frames);
        CHECK(d.pending_bytes() == 0);
    }
    helix::KlippyFrameDecoder d;
    collect(d, std::string("ack") + '\x03' + "partial-batch");
    CHECK(d.pending_bytes() == 13);
}

TEST_CASE("decoder bounds what it buffers, and reset recovers", "[belt][decoder]") {
    // A peer that never sends a terminator must not exhaust a 512 MB printer board.
    helix::KlippyFrameDecoder d;
    const std::string junk(1024 * 1024, 'x');
    for (int i = 0; i < 8; ++i) {
        collect(d, junk);
    }
    REQUIRE(d.overflowed());
    CHECK(d.pending_bytes() <= helix::KlippyFrameDecoder::kMaxPendingBytes);

    d.reset();
    CHECK(d.pending_bytes() == 0);
    CHECK_FALSE(d.overflowed());
    CHECK(collect(d, std::string("fresh") + '\x03') == std::vector<std::string>{"fresh"});
}
