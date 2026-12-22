// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 tokenized-log encoder unmodified --
//                 firmware/helixscreen-esp32/components/helixnet/shim/log_token.{h,cpp}.
//                 That is production firmware code; this gate only scans include/ and
//                 src/, so a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_logtok.cpp
 * @brief The ESP32 tokenized-log record encoder (#1915), on the host.
 *
 * The corpus pins every record against tests/fixtures/logtok/corpus.json, which
 * also holds fmt::format's text for each; tests/python/test_detokenize_log.py
 * decodes the same records and must reproduce that text. Regenerate the fixture
 * after an intended format change with HELIX_LOGTOK_REGEN=1.
 */

// The encoder is one firmware .cpp with no ESP-IDF dependency; compiling it into
// this unit keeps the firmware tree out of the test build's source lists.
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "firmware/helixscreen-esp32/components/helixnet/shim/log_token.cpp"
#include "hv/json.hpp"

using namespace helix::logtok;

namespace {

std::string corpus_path() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/logtok/corpus.json";
}

template <typename... Args>
std::string record_line(int level, uint32_t token, const Args&... args) {
    uint8_t rec[kMaxRecordBytes];
    const size_t n = encode_record(level, token, fmt::make_format_args(args...), rec, sizeof rec);
    char line[kMaxLineChars];
    line[0] = '$';
    base64_encode(rec, n, line + 1, sizeof line - 1);
    return line;
}

template <typename... Args>
std::vector<uint8_t> record_bytes(int level, uint32_t token, size_t cap, const Args&... args) {
    std::vector<uint8_t> rec(cap);
    rec.resize(encode_record(level, token, fmt::make_format_args(args...), rec.data(), cap));
    return rec;
}

struct Entry {
    std::string fmt;
    uint32_t token;
    std::string line;
    std::string text;
};

template <typename... Args>
Entry entry(uint32_t token, fmt::format_string<Args...> f, const Args&... args) {
    return {std::string(f.get().data(), f.get().size()), token, record_line(2, token, args...),
            fmt::format(f, args...)};
}

// Real format strings from the tree (and their spec shapes, ranked by use),
// plus the value edges fmt's `{}` treats specially.
std::vector<Entry> corpus() {
    const std::string fan = "part_fan";
    const std::string_view method = "printer.gcode.script";
    return {
        entry(0, "[FavoriteMacroConfigModal] Selected color: 0x{:06X}", 0x1a2b3c),
        entry(57, "[GCode::Builder]     Raw toolpath segments:    {:>8}", size_t{123456}),
        entry(130, "[SPIN] start={:3d} end={:3d} sweep={:3d} [range: {:3d}-{:3d}]", 5, -90, 270, 0,
              360),
        entry(201, "[MoonrakerClientMock] SET_FAN_SPEED FAN={} SPEED={:.2f}", fan, 0.5),
        entry(300, "[K2StockSource] capable: poll every {} s at prob >= {:.3}", 30, 0.8125),
        entry(415, "[LabelPrinterSettings] set_usb_vid(0x{:04x})", uint16_t{0x4b43}),
        entry(16383, "[MoonrakerClientMock] T{} offsets calibrated: x={:.4f} y={:.4f} z={:.4f}", 1,
              -0.0125, 3.14159, 0.0f),
        entry(16384, "[Fbdev Backend] Cleared framebuffer to 0x{:08X} ({}x{}, {}bpp)",
              uint32_t{0xff000000u}, 800, 480, 32),
        entry(70000, "{} Refusing homing G-code during active print (state={}): '{}'", "[Gcode]",
              "printing", "G28"),
        entry(70001, "[BeltDsp] {}-point PSD at {} Hz bandwidth took {:.1f} ms - {}", 4096, 3200.0,
              12.345f, true),
        entry(70002, "[Moonraker API] {}: {}", method, "Klipper reports: \"Must home axis first\""),
        entry(70003,
              "[Temp] extruder {}\xc2\xb0"
              "C target {} ({:+} / {:+.1f})",
              215.5, 100.0, 5, -2.25),
        entry(70004, "flag={} c={} min={} max={}", false, 'x', std::numeric_limits<int64_t>::min(),
              std::numeric_limits<uint64_t>::max()),
        entry(70005, "ratio={} eps={} big={} third={}", 0.1f, 1e-7, 1e20, 1.0 / 3.0),
        entry(70006, "nan={} inf={} neg0={}", std::nan(""),
              -std::numeric_limits<double>::infinity(), -0.0),
        entry(70007, "braces {{literal}} {1} before {0}", "a", "b"),
        entry(70008, "[{:>{}}|{:<6}|{:^7}|{:*^9}]", "x", 4, "ab", "mid", 42),
        entry(70009, "ptr={} hex={:#x} oct={:o} bin={:b}",
              reinterpret_cast<const void*>(0x3fc8a000), 255, 8, 5u),
        entry(70010, "byte={} short={} char-as-int={:d}", uint8_t{200}, int16_t{-300}, 'A'),
        entry(70011, "no arguments at all"),
    };
}

} // namespace

TEST_CASE("logtok: what does not fit in a record is cut or dropped, and flagged", "[tokenlog]") {
    const auto cut = record_bytes(2, 5, kMaxRecordBytes, 7, std::string(500, 'q'));
    REQUIRE(cut.size() == kMaxRecordBytes);
    CHECK(cut[0] == (2 | kTruncatedFlag));
    // level, token, int tag + value, then the cut string's tag and 2-byte length.
    CHECK(cut[4] == static_cast<uint8_t>(ArgTag::kStringCut));
    CHECK(((cut[5] & 0x7f) | (cut[6] << 7)) == static_cast<int>(kMaxRecordBytes - 7));
    CHECK(cut.back() == 'q');

    // The double needs 9 bytes; only the int fits after level and token.
    CHECK(record_bytes(4, 1, 6, 1, 2.0) == std::vector<uint8_t>{4 | kTruncatedFlag, 1, 1, 2});
}

#if defined(__ELF__)
namespace {
template <size_t N> int classify(Site<N>&&) {
    return 1;
}
int classify(const std::string&) {
    return 2;
}
std::string take(const std::string& s) {
    return s;
}
int no_args() {
    return 7;
}
} // namespace

TEST_CASE("logtok: the call-site wrapper", "[tokenlog]") {
    const std::string s = "runtime";
    CHECK(classify(HELIX_LOGTOK_ARGS("lit {}")) == 1);
    CHECK(classify(HELIX_LOGTOK_ARGS("a"
                                     "b")) == 1);
    CHECK(classify(HELIX_LOGTOK_ARGS(s)) == 2);
    // A function that is not a log call still gets its string back.
    CHECK(take(HELIX_LOGTOK_ARGS("abc")) == "abc");
    CHECK(no_args(HELIX_LOGTOK_ARGS()) == 7);
    // Two sites with the same text are two tokens: each site has its own entry.
    auto a = HELIX_LOGTOK_ARGS("same");
    auto b = HELIX_LOGTOK_ARGS("same");
    CHECK(a.token != b.token);
    // A non-literal gets no section entry, and so no token.
    CHECK(HELIX_LOGTOK_TOKEN(s, false) == 0);
    CHECK(HELIX_LOGTOK_TOKEN("lit", true) != 0);
}
#endif

TEST_CASE("logtok: the corpus matches the checked-in fixture", "[tokenlog]") {
    const auto entries = corpus();
    nlohmann::json want = nlohmann::json::array();
    for (const Entry& e : entries) {
        want.push_back({{"fmt", e.fmt}, {"token", e.token}, {"line", e.line}, {"text", e.text}});
    }
    if (std::getenv("HELIX_LOGTOK_REGEN") != nullptr) {
        std::ofstream(corpus_path()) << want.dump(1) << "\n";
    }
    std::ifstream in(corpus_path());
    REQUIRE(in.good());
    const auto have = nlohmann::json::parse(in, nullptr, false);
    REQUIRE_FALSE(have.is_discarded());
    REQUIRE(have.size() == want.size());
    for (size_t i = 0; i < want.size(); ++i) {
        INFO(want[i]["fmt"].get<std::string>());
        CHECK(have[i] == want[i]);
    }
}
