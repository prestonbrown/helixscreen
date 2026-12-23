// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "format_utils.h"
#include "timelapse_playback.h"

#include <algorithm>
#include <numeric>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;

TEST_CASE("Video open: the action and card badge", "[timelapse][player][routing]") {
    using A = VideoOpenAction;
    struct Row {
        const char* name;
        bool decoder, board, local, stream, printing;
        const char* url;
        A action;
        int badge; ///< 0 none, 1 play here, 2 phone
    };
    const char* u = "http://x/v.mp4";
    const Row table[] = {
        {"local plays", true, true, true, false, false, "", A::PlayInApp, 1},
        {"local ignores streaming", true, true, true, true, false, u, A::PlayInApp, 1},
        {"remote downloads", true, true, false, false, false, u, A::DownloadThenPlay, 1},
        {"remote streams", true, true, false, true, false, u, A::StreamInApp, 1},
        {"stream without a decoder", false, true, false, true, false, u, A::PhoneQr, 2},
        {"no decoder", false, true, true, false, false, u, A::PhoneQr, 2},
        {"weak board", true, false, true, false, false, u, A::PhoneQr, 2},
        {"no decoder, no URL", false, true, true, false, false, "", A::NoPlayerToast, 0},
        {"weak board, no URL", true, false, false, false, false, "", A::NoPlayerToast, 0},
        {"printing, local", true, true, true, false, true, u, A::PhoneQr, 2},
        {"printing, remote stream", true, true, false, true, true, u, A::PhoneQr, 2},
        {"printing, no URL", true, true, true, false, true, "", A::NoPlayerToast, 0},
    };
    for (const auto& row : table) {
        INFO(row.name);
        VideoOpenInputs in;
        in.decoder_available = row.decoder;
        in.board_can_decode = row.board;
        in.moonraker_local = row.local;
        in.can_stream = row.stream;
        in.print_active = row.printing;
        in.phone_url = row.url;
        CHECK(choose_video_open_action(in) == row.action);
        CHECK(tap_badge_for(row.action) == row.badge);
    }
    CHECK(inapp_player_supported(helix::PlatformTier::STANDARD));
    CHECK(inapp_player_supported(helix::PlatformTier::BASIC));
    CHECK_FALSE(inapp_player_supported(helix::PlatformTier::EMBEDDED));
}

TEST_CASE("Probe: ffprobe output and ffmpeg's header give size, rate and duration",
          "[timelapse][player][probe]") {
    struct Row {
        const char* name;
        bool header; ///< ffmpeg's stderr header rather than ffprobe's key=value
        const char* text;
        int width, height; ///< 0 width: no answer
        double fps, duration_s;
    };
    const Row table[] = {
        {"ffprobe", false,
         "width=1280\nheight=720\nr_frame_rate=30/1\n"
         "avg_frame_rate=30000/1001\nduration=10.000000\n",
         1280, 720, 29.97, 10.0},
        {"unusable average rate", false,
         "width=640\nheight=480\nr_frame_rate=25/1\navg_frame_rate=0/0\nduration=N/A\n", 640, 480,
         25.0, 0.0},
        {"empty", false, "", 0, 0, 0.0, 0.0},
        {"no height", false, "width=1280\nduration=3.0\n", 0, 0, 0.0, 0.0},
        {"zero size", false, "width=0\nheight=0\n", 0, 0, 0.0, 0.0},
        {"header", true,
         "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from 'test.mp4':\n"
         "  Duration: 00:01:05.50, start: 0.000000, bitrate: 42 kb/s\n"
         "  Stream #0:0[0x1](und): Video: h264 (High) (avc1 / 0x31637661), "
         "yuv420p(progressive), 1280x720 [SAR 1:1 DAR 16:9], 39 kb/s, 30 fps, 30 tbr, "
         "15360 tbn (default)\n"
         "At least one output file must be specified\n",
         1280, 720, 30.0, 65.5},
        {"header, fractional rate, no duration", true,
         "  Duration: N/A, bitrate: N/A\n"
         "  Stream #0:0: Video: mjpeg, yuvj420p(pc), 640x480, 23.98 fps, 23.98 tbr\n",
         640, 480, 23.98, 0.0},
        {"header of nothing", true, "No such file or directory\n", 0, 0, 0.0, 0.0},
        {"header without video", true, "  Stream #0:0: Audio: aac, 44100 Hz, stereo\n", 0, 0, 0.0,
         0.0},
    };
    for (const auto& row : table) {
        INFO(row.name);
        const auto info = row.header ? parse_ffmpeg_header(row.text) : parse_ffprobe_info(row.text);
        REQUIRE(static_cast<bool>(info) == (row.width > 0));
        if (info) {
            CHECK(info->width == row.width);
            CHECK(info->height == row.height);
            CHECK(info->fps == Catch::Approx(row.fps).margin(0.01));
            CHECK(info->duration_s == Catch::Approx(row.duration_s));
        }
    }
    // The pacing rate is the video's when sane, else 30.
    CHECK(effective_fps(24.0) == 24.0);
    CHECK(effective_fps(0.0) == 30.0);
    CHECK(effective_fps(-5.0) == 30.0);
    CHECK(effective_fps(1000.0) == 30.0);
}

TEST_CASE("Frame size: a video fits the box, in the display's raw layout",
          "[timelapse][player][format]") {
    struct Row {
        const char* name;
        FrameSize video, box, fit;
    };
    const Row table[] = {
        {"width-bound", {1280, 720}, {800, 480}, {800, 450}},
        {"height-bound", {640, 480}, {800, 480}, {640, 480}},
        {"small box", {1280, 720}, {480, 272}, {480, 270}},
        {"scaled up", {320, 240}, {800, 480}, {640, 480}},
        {"odd rounds down to even", {1000, 1000}, {801, 333}, {332, 332}},
        {"no video width", {0, 720}, {800, 480}, {0, 0}},
        {"no box", {1280, 720}, {0, 0}, {0, 0}},
    };
    for (const auto& row : table) {
        INFO(row.name);
        const auto s = fit_frame(row.video, row.box);
        CHECK(s.width == row.fit.width);
        CHECK(s.height == row.fit.height);
        CHECK(s.empty() == row.fit.empty());
    }
    CHECK(frame_bytes({800, 450}, raw_format_for_display_bpp(16)) == 800u * 450u * 2u);
    CHECK(frame_bytes({800, 450}, raw_format_for_display_bpp(24)) == 800u * 450u * 3u);
    CHECK(frame_bytes({800, 450}, raw_format_for_display_bpp(32)) == 800u * 450u * 4u);
    CHECK(frame_bytes({}, RawPixelFormat::Rgb565) == 0u);
}

// --- ffmpeg arguments ---

static bool has_arg_pair(const std::vector<std::string>& args, const std::string& flag,
                         const std::string& value) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == flag && args[i + 1] == value) {
            return true;
        }
    }
    return false;
}

static ptrdiff_t arg_index(const std::vector<std::string>& args, const std::string& word) {
    auto it = std::find(args.begin(), args.end(), word);
    return it == args.end() ? -1 : it - args.begin();
}

TEST_CASE("Decode, seek and probe args: raw frames of the fitted size on stdout",
          "[timelapse][player][args]") {
    const auto args =
        ffmpeg_decode_args("/data/tl/a b.mp4", 0.0, {800, 450}, RawPixelFormat::Rgb565);
    REQUIRE_FALSE(args.empty());
    CHECK(args.front() == "ffmpeg");
    CHECK(has_arg_pair(args, "-i", "/data/tl/a b.mp4"));
    CHECK(has_arg_pair(args, "-pix_fmt", "rgb565le"));
    CHECK(has_arg_pair(args, "-f", "rawvideo"));
    CHECK(args.back() == "-");
    CHECK(arg_index(args, "-an") >= 0);
    CHECK(arg_index(args, "-nostdin") >= 0);
    const auto vf = arg_index(args, "-vf");
    REQUIRE(vf >= 0);
    CHECK(args[static_cast<size_t>(vf) + 1].rfind("scale=800:450", 0) == 0);

    // One thread each for the decoder, the filters and the raw encoder.
    const auto in = arg_index(args, "-i");
    int before = 0, after = 0;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "-threads" && args[i + 1] == "1") {
            (static_cast<ptrdiff_t>(i) < in ? before : after)++;
        }
    }
    CHECK(before == 1);
    CHECK(after == 1);
    CHECK(has_arg_pair(args, "-filter_threads", "1"));
    CHECK(arg_index(args, "-probesize") < in);
    // nobuffer stops an MP4 part way through.
    CHECK(arg_index(args, "nobuffer") < 0);
    CHECK(arg_index(args, "-ss") < 0);

    const auto seek = ffmpeg_decode_args("/v.mp4", 12.5, {640, 480}, RawPixelFormat::Xrgb8888);
    const auto ss = arg_index(seek, "-ss");
    REQUIRE(ss >= 0);
    CHECK(ss < arg_index(seek, "-i"));
    CHECK(seek[static_cast<size_t>(ss) + 1] == "12.500");
    CHECK(has_arg_pair(seek, "-pix_fmt", "bgra"));
    CHECK(has_arg_pair(ffmpeg_decode_args("/v.mp4", 0.0, {640, 480}, RawPixelFormat::Rgb888),
                       "-pix_fmt", "bgr24"));

    const auto probe = ffprobe_info_args("/v.mp4");
    CHECK(probe.front() == "ffprobe");
    CHECK(probe.back() == "/v.mp4");
    const auto header = ffmpeg_header_args("/v.mp4");
    CHECK(header.front() == "ffmpeg");
    CHECK(has_arg_pair(header, "-i", "/v.mp4"));
}

TEST_CASE("Stream args: a URL is read over http and by the timelapse demuxers only",
          "[timelapse][player][args]") {
    const std::string url = "http://127.0.0.1:40000/0123abcd/video.mp4";
    const auto decode = ffmpeg_decode_args(url, 3.0, {640, 480}, RawPixelFormat::Xrgb8888);
    const auto in = arg_index(decode, "-i");
    REQUIRE(in >= 0);
    CHECK(has_arg_pair(decode, "-protocol_whitelist", "http,tcp"));
    CHECK(has_arg_pair(decode, "-format_whitelist", "mov,matroska,avi"));
    CHECK(arg_index(decode, "-format_whitelist") < in);
    CHECK(arg_index(decode, "-protocol_whitelist") < in);

    const auto probe = ffprobe_info_args(url);
    CHECK(probe.back() == url);
    CHECK(has_arg_pair(probe, "-format_whitelist", "mov,matroska,avi"));
    CHECK(has_arg_pair(probe, "-protocol_whitelist", "http,tcp"));

    const auto header = ffmpeg_header_args(url);
    CHECK(has_arg_pair(header, "-format_whitelist", "mov,matroska,avi"));
    CHECK(arg_index(header, "-format_whitelist") < arg_index(header, "-i"));

    SECTION("a local file keeps every demuxer") {
        CHECK(arg_index(ffmpeg_decode_args("/v.mp4", 0.0, {640, 480}, RawPixelFormat::Rgb565),
                        "-format_whitelist") < 0);
        CHECK(arg_index(ffprobe_info_args("/v.mp4"), "-protocol_whitelist") < 0);
    }
}

TEST_CASE("Protocols: http counts only when ffmpeg lists it as an input",
          "[timelapse][player][args]") {
    const std::string with_http = "Supported file protocols:\nInput:\n  file\n  http\n  "
                                  "https\nOutput:\n  file\n  http\n";
    const std::string output_only = "Supported file protocols:\nInput:\n  file\n  pipe\n"
                                    "Output:\n  file\n  http\n";
    const std::string https_only = "Supported file protocols:\r\nInput:\r\n  file\r\n  "
                                   "https\r\nOutput:\r\n  file\r\n";
    CHECK(ffmpeg_lists_input_protocol(with_http, "http"));
    CHECK_FALSE(ffmpeg_lists_input_protocol(output_only, "http"));
    CHECK_FALSE(ffmpeg_lists_input_protocol(https_only, "http"));
    CHECK_FALSE(ffmpeg_lists_input_protocol("", "http"));
}

TEST_CASE("Scrub: permille, seconds and the elapsed label, clamped", "[timelapse][player][scrub]") {
    CHECK(seek_seconds_for(500, 60.0) == Catch::Approx(30.0));
    CHECK(seek_seconds_for(0, 60.0) == 0.0);
    CHECK(seek_seconds_for(-10, 60.0) == 0.0);
    CHECK(seek_seconds_for(1000, 60.0) < 60.0);
    CHECK(seek_seconds_for(2000, 60.0) < 60.0);
    CHECK(seek_seconds_for(500, 0.0) == 0.0);
    CHECK(permille_for(15.0, 60.0) == 250);
    CHECK(permille_for(90.0, 60.0) == 1000);
    CHECK(permille_for(-1.0, 60.0) == 0);
    CHECK(permille_for(5.0, 0.0) == 0);

    // Playing shows the presented frame's time; scrubbing follows the finger.
    CHECK(elapsed_label_seconds(false, 900, 3.4, 10.0) == Catch::Approx(3.4));
    CHECK(elapsed_label_seconds(true, 500, 3.4, 10.0) == Catch::Approx(5.0));
    CHECK(elapsed_label_seconds(true, 1000, 3.4, 10.0) == Catch::Approx(10.0));
    CHECK(elapsed_label_seconds(true, -5, 3.4, 10.0) == 0.0);
    CHECK(elapsed_label_seconds(true, 500, 3.4, 0.0) == 0.0);

    CHECK(helix::format::clock(9.9) == "0:09");
    CHECK(helix::format::clock(65.0) == "1:05");
    CHECK(helix::format::clock(3725.0) == "1:02:05");
    CHECK(helix::format::clock(-3.0) == "0:00");
}

// --- Pacing ---

TEST_CASE("Pacing: wait, send at once, or restart the clock", "[timelapse][player][pace]") {
    struct Row {
        const char* name;
        double elapsed_s, lead_s, wait_s;
        bool reanchor;
    };
    // Frame 10 at 20 fps is due at 0.5 s.
    const Row table[] = {
        {"early waits", 0.4, 0.0, 0.1, false},
        {"lead shortens the wait", 0.4, 0.05, 0.05, false},
        {"inside the lead", 0.47, 0.05, 0.0, false},
        {"slightly late", 0.6, 0.0, 0.0, false},
        {"far behind", 1.0, 0.0, 0.0, true},
        {"far behind with a lead", 1.0, 0.05, 0.0, true},
    };
    for (const auto& row : table) {
        INFO(row.name);
        const auto d = pace_frame(10, 20.0, row.elapsed_s, row.lead_s);
        CHECK(d.wait_s == Catch::Approx(row.wait_s).margin(1e-9));
        CHECK(d.reanchor == row.reanchor);
    }
}

// --- The decoder-to-UI handoff ---

namespace {

struct Shown {
    int64_t index = -1;
    std::vector<uint8_t> pixels;
};

Shown show(FrameExchange& x, double now) {
    Shown out;
    x.consume_due(now, [&](const uint8_t* p, FrameSize s, int64_t idx) {
        out.pixels.assign(p, p + static_cast<size_t>(s.width * s.height));
        out.index = idx;
    });
    return out;
}

void put(FrameExchange& x, uint8_t value, int64_t index, double due, double now = -1.0,
         uint64_t generation = 0) {
    std::vector<uint8_t> f{value};
    x.publish(f, {1, 1}, index, due, now, generation);
}

/// Every published frame is in exactly one bucket.
void check_accounted(const FrameExchange& x) {
    const auto st = x.stats();
    CHECK(st.published == st.shown + st.skipped_late + st.replaced_late + st.replaced_early +
                              st.discarded + st.queued);
}

} // namespace

TEST_CASE("Exchange: a frame published early waits for its time, then shows",
          "[timelapse][player][exchange]") {
    FrameExchange x;
    put(x, 7, 0, 10.0);
    CHECK(show(x, 9.99).index == -1);
    CHECK(x.pending() == 1);
    const Shown s = show(x, 10.0);
    CHECK(s.index == 0);
    CHECK(s.pixels == std::vector<uint8_t>{7});
    CHECK(x.pending() == 0);
    CHECK(show(x, 10.1).index == -1);
}

TEST_CASE("Exchange: frames on time are all shown, in order", "[timelapse][player][exchange]") {
    FrameExchange x;
    for (int i = 0; i < 30; ++i) {
        put(x, static_cast<uint8_t>(i), i, 1.0 + i / 30.0);
        if (i > 0) {
            CHECK(show(x, 1.0 + (i - 1) / 30.0 + 0.004).index == i - 1);
        }
    }
    CHECK(show(x, 2.0).index == 29);
    const auto st = x.stats();
    CHECK(st.published == 30);
    CHECK(st.shown == 30);
    CHECK(st.dropped() == 0);
    check_accounted(x);
}

TEST_CASE("Exchange: a late UI skips frames and a full queue drops its oldest",
          "[timelapse][player][exchange]") {
    FrameExchange late;
    put(late, 1, 0, 1.0);
    put(late, 2, 1, 1.033);
    CHECK(show(late, 1.05).index == 1);
    CHECK(late.stats().skipped_late == 1);
    CHECK(late.stats().dropped() == 1);
    check_accounted(late);

    FrameExchange full;
    for (int i = 0; i < static_cast<int>(FrameExchange::kSlots) + 1; ++i) {
        put(full, static_cast<uint8_t>(i), i, 1.0 + i, 0.5);
    }
    CHECK(full.pending() == FrameExchange::kSlots);
    CHECK(full.stats().dropped() == 1);
    CHECK(show(full, 2.0).index == 1);
    check_accounted(full);

    // Pushed out after its time: the UI's lateness.
    FrameExchange stale;
    for (int i = 0; i < static_cast<int>(FrameExchange::kSlots); ++i) {
        put(stale, static_cast<uint8_t>(i), i, 1.0 + i / 30.0, 0.9);
    }
    put(stale, 9, 3, 1.1, 1.08);
    CHECK(stale.stats().replaced_late == 1);
    CHECK(stale.stats().replaced_early == 0);
    CHECK(stale.stats().dropped() == 1);
    check_accounted(stale);
}

TEST_CASE("Exchange: a pause pushes the queued frames' times back",
          "[timelapse][player][exchange]") {
    FrameExchange x;
    put(x, 1, 0, 1.0);
    x.shift_due(5.0);
    CHECK(show(x, 1.0).index == -1);
    CHECK(show(x, 6.0).index == 0);
}

TEST_CASE("Exchange: after a seek, nothing from the old run shows",
          "[timelapse][player][exchange]") {
    FrameExchange x;
    put(x, 1, 0, 1.0, 0.9, 0);
    put(x, 2, 1, 1.033, 0.9, 0);
    x.begin_generation(1);
    CHECK(x.pending() == 0);
    // A frame the old run had in flight when the seek landed.
    put(x, 3, 2, 1.066, 0.95, 0);
    CHECK(x.pending() == 0);
    put(x, 4, 300, 1.1, 1.0, 1);
    const Shown s = show(x, 1.1);
    CHECK(s.index == 300);
    const auto st = x.stats();
    CHECK(st.discarded == 3);
    CHECK(st.dropped() == 0);
    check_accounted(x);
}

// --- Frame assembly from a byte stream ---

TEST_CASE("Assembler: chunks across frame edges come out whole, with the reader swapping one out",
          "[timelapse][player][assembler]") {
    constexpr size_t kFrame = 6;
    FrameAssembler a(kFrame);
    std::vector<uint8_t> stream(kFrame * 3 + 2);
    std::iota(stream.begin(), stream.end(), uint8_t{0});

    std::vector<std::vector<uint8_t>> frames;
    const size_t chunks[] = {4, 5, 1, 7, 3};
    size_t pos = 0;
    for (size_t c : chunks) {
        a.feed(stream.data() + pos, c, [&](std::vector<uint8_t>& f) {
            // Taking the buffer must not leave the next frame short.
            frames.emplace_back();
            frames.back().swap(f);
        });
        pos += c;
    }
    REQUIRE(pos == stream.size());
    REQUIRE(frames.size() == 3);
    for (size_t i = 0; i < frames.size(); ++i) {
        CHECK(frames[i] ==
              std::vector<uint8_t>(stream.begin() + i * kFrame, stream.begin() + (i + 1) * kFrame));
    }
    CHECK(a.partial() == 2);
}

TEST_CASE("Assembler: the zero-copy reader path completes exactly at the frame size",
          "[timelapse][player][assembler]") {
    FrameAssembler a(4);
    CHECK(a.want() == 4);
    a.tail()[0] = 9;
    CHECK_FALSE(a.commit(1));
    CHECK(a.want() == 3);
    CHECK(a.partial() == 1);
    a.tail()[0] = 8;
    a.tail()[1] = 7;
    a.tail()[2] = 6;
    CHECK(a.commit(3));
    CHECK(a.frame() == std::vector<uint8_t>{9, 8, 7, 6});
    CHECK(a.partial() == 0);
    CHECK(a.want() == 4);
}

TEST_CASE("timelapse: reading without progress stalls, a pause between reads does not",
          "[timelapse][player]") {
    StallWatch watch(5.0);
    watch.reset(100.0);
    watch.enter(100.0);
    watch.leave(101.0); // paused here for 60 s
    watch.enter(161.0);
    CHECK_FALSE(watch.stalled(161.0));
    // Reading time on both sides of the pause adds up: 1 s + 4.5 s.
    CHECK_FALSE(watch.stalled(164.5));
    CHECK(watch.stalled(165.5));
    watch.progress(165.5);
    CHECK_FALSE(watch.stalled(170.0));
}

TEST_CASE("timelapse: a decoder check keeps a yes and asks a no again later",
          "[timelapse][player]") {
    SettledCheck check(30.0);
    int asked = 0;
    bool answer = false;
    auto probe = [&] {
        ++asked;
        return answer;
    };
    CHECK_FALSE(check.get(100.0, probe));
    CHECK_FALSE(check.get(110.0, probe));
    CHECK(asked == 1);
    answer = true;
    CHECK(check.get(130.0, probe));
    CHECK(asked == 2);
    answer = false;
    CHECK(check.get(500.0, probe));
    CHECK(asked == 2);
}
