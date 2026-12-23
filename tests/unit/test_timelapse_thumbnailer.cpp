// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_thumbnailer.h"

#include <algorithm>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;

namespace {

ptrdiff_t position(const std::vector<std::string>& args, const std::string& word) {
    auto it = std::find(args.begin(), args.end(), word);
    return it == args.end() ? -1 : it - args.begin();
}

bool pair_at(const std::vector<std::string>& args, ptrdiff_t at, const std::string& flag,
             const std::string& value) {
    return at >= 0 && static_cast<size_t>(at) + 1 < args.size() &&
           args[static_cast<size_t>(at)] == flag && args[static_cast<size_t>(at) + 1] == value;
}

} // namespace

TEST_CASE("Thumbnailer: companion thumbnail lookup", "[timelapse][thumbnailer]") {
    struct Row {
        const char* video;
        std::set<std::string> listing;
        const char* companion;
    };
    const Row rows[] = {
        // moonraker-timelapse's preview <name>.jpg
        {"tl_0506.mp4", {"tl_0506.mp4", "tl_0506.jpg"}, "tl_0506.jpg"},
        {"benchy.mp4", {"benchy.mp4", "benchy.thumb.jpg"}, "benchy.thumb.jpg"},
        // the plugin preview wins
        {"benchy.mp4", {"benchy.mp4", "benchy.jpg", "benchy.thumb.jpg"}, "benchy.jpg"},
        {"benchy.mp4", {"benchy.mp4", "other.jpg"}, ""},
        {"a.b.mp4", {"a.b.mp4", "a.jpg", "a.b.jpg"}, "a.b.jpg"},
        {"clip", {"clip", "clip.jpg"}, "clip.jpg"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.video, row.companion);
        CHECK(find_companion_thumbnail(row.video, row.listing) == row.companion);
    }
}

TEST_CASE("Thumbnailer: ffmpeg argument list for the first and last frame",
          "[timelapse][thumbnailer]") {
    // The hostile name stays one argv element: nothing is shell-interpreted.
    const std::string video = "/v/$(rm -rf /).mp4";
    const auto args = ffmpeg_extract_args(video, "/c/a.jpg", ExtractFrame::First);

    REQUIRE(args.front() == "ffmpeg");
    CHECK(args[1] == "-y");
    const auto in = position(args, "-i");
    REQUIRE(in > 0);
    CHECK(args[static_cast<size_t>(in) + 1] == video);
    CHECK(pair_at(args, position(args, "-vframes"), "-vframes", "1"));
    CHECK(pair_at(args, position(args, "-q:v"), "-q:v", "3"));
    // Small enough that pre-scaling it is a cheap decode.
    CHECK(pair_at(args, position(args, "-vf"), "-vf", "scale=480:-2"));
    CHECK(args.back() == "/c/a.jpg");
    CHECK(position(args, "-sseof") < 0);

    // The last frame seeks from the end, before the input.
    const auto last = ffmpeg_extract_args(video, "/c/a.jpg", ExtractFrame::Last);
    const auto sseof = position(last, "-sseof");
    REQUIRE(sseof > 0);
    CHECK(pair_at(last, sseof, "-sseof", "-1"));
    CHECK(sseof < position(last, "-i"));
    CHECK(last.back() == "/c/a.jpg");
}

TEST_CASE("Thumbnailer: extraction runs as lean as the player's decoder",
          "[timelapse][thumbnailer]") {
    for (const auto frame : {ExtractFrame::First, ExtractFrame::Last}) {
        const auto args = ffmpeg_extract_args("/v/a.mkv", "/c/a.jpg", frame);
        const auto in = position(args, "-i");
        REQUIRE(in > 0);
        // The shared input options, in order, before -i.
        const auto lean_in = ffmpeg_lean_input_args();
        const auto at = std::search(args.begin(), args.end(), lean_in.begin(), lean_in.end());
        REQUIRE(at != args.end());
        CHECK(at - args.begin() < in);
        // The shared output options just before the output file.
        const auto lean_out = ffmpeg_lean_output_args();
        REQUIRE(args.size() > lean_out.size() + 1);
        CHECK(std::equal(lean_out.begin(), lean_out.end(),
                         args.end() - 1 - static_cast<ptrdiff_t>(lean_out.size())));
    }
    // What those options are: one thread everywhere and a small probe.
    const auto lean_in = ffmpeg_lean_input_args();
    CHECK(pair_at(lean_in, position(lean_in, "-threads"), "-threads", "1"));
    CHECK(pair_at(lean_in, position(lean_in, "-filter_threads"), "-filter_threads", "1"));
    CHECK(position(lean_in, "-probesize") >= 0);
    CHECK(position(lean_in, "nobuffer") < 0);
    CHECK(ffmpeg_lean_output_args() == std::vector<std::string>{"-threads", "1"});
}

TEST_CASE("Thumbnailer: a frame is extracted only for a local video with no preview",
          "[timelapse][thumbnailer]") {
    ThumbnailExtractInputs in;
    in.has_companion = false;
    in.ffmpeg_available = true;
    in.moonraker_local = true;
    in.print_active = false;
    in.already_failed = false;
    CHECK(should_extract_thumbnail(in));

    SECTION("a companion preview wins") {
        in.has_companion = true;
        CHECK_FALSE(should_extract_thumbnail(in));
    }
    SECTION("no ffmpeg") {
        in.ffmpeg_available = false;
        CHECK_FALSE(should_extract_thumbnail(in));
    }
    SECTION("a remote Moonraker: the video is not on this disk") {
        in.moonraker_local = false;
        CHECK_FALSE(should_extract_thumbnail(in));
    }
    SECTION("a print is running") {
        in.print_active = true;
        CHECK_FALSE(should_extract_thumbnail(in));
    }
    SECTION("this file already failed") {
        in.already_failed = true;
        CHECK_FALSE(should_extract_thumbnail(in));
    }
}

TEST_CASE("Thumbnailer: video file filtering", "[timelapse][thumbnailer]") {
    REQUIRE(is_video_file("benchy.mp4") == true);
    REQUIRE(is_video_file("print.mkv") == true);
    REQUIRE(is_video_file("timelapse.avi") == true);
    REQUIRE(is_video_file("thumbnail.jpg") == false);
    REQUIRE(is_video_file("benchy.thumb.jpg") == false);
    REQUIRE(is_video_file("config.cfg") == false);
    REQUIRE(is_video_file("") == false);
}

TEST_CASE("Phone URL: a loopback Moonraker is reached on the LAN address",
          "[timelapse][videos][phone]") {
    CHECK(phone_video_url("http://127.0.0.1:7125", "a.mp4", "192.168.1.50") ==
          "http://192.168.1.50:7125/server/files/timelapse/a.mp4");
    CHECK(phone_video_url("http://localhost:7125", "a.mp4", "192.168.1.50") ==
          "http://192.168.1.50:7125/server/files/timelapse/a.mp4");
    CHECK(phone_video_url("http://[::1]:7125", "a.mp4", "192.168.1.50") ==
          "http://192.168.1.50:7125/server/files/timelapse/a.mp4");
    CHECK(phone_video_url("http://localhost", "a.mp4", "192.168.1.50") ==
          "http://192.168.1.50/server/files/timelapse/a.mp4");
}

TEST_CASE("Phone URL: no address a phone could reach gives no URL", "[timelapse][videos][phone]") {
    CHECK(phone_video_url("http://127.0.0.1:7125", "a.mp4", "").empty());
    CHECK(phone_video_url("", "a.mp4", "192.168.1.50").empty());
    CHECK(phone_video_url("not a url", "a.mp4", "192.168.1.50").empty());
}

TEST_CASE("Phone URL: the file name is percent-encoded", "[timelapse][videos][phone]") {
    CHECK(phone_video_url("http://192.168.1.20:7125", "my print #2 & co.mp4", "") ==
          "http://192.168.1.20:7125/server/files/timelapse/my%20print%20%232%20%26%20co.mp4");
}
