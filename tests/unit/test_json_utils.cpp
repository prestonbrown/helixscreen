// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "json_nonfinite.h"
#include "json_utils.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

#include "../catch_amalgamated.hpp"

using nlohmann::json;

namespace ju = helix::json_util;

// Non-object receiver — every helper must survive `j` itself not being an
// object. nlohmann's .value() throws type_error.306 here; contains() returns
// false without throwing, which is what the helpers are built on.

TEST_CASE("helpers return default when receiver is not an object", "[json_utils]") {
    const json nul = json(nullptr);
    const json arr = json::array({1, 2, 3});
    const json str = json("a bare string");
    const json num = json(42);

    for (const json& j : {nul, arr, str, num}) {
        CHECK(ju::safe_string(j, "k", "d") == "d");
        CHECK(ju::safe_int(j, "k", -1) == -1);
        CHECK(ju::safe_float(j, "k", -1.0f) == -1.0f);
        CHECK(ju::safe_double(j, "k", -1.0) == -1.0);
        CHECK(ju::safe_bool(j, "k", true) == true);
        CHECK(ju::safe_int64(j, "k", -1) == -1);
        CHECK(ju::safe_uint64(j, "k", 7u) == 7u);
        CHECK(ju::safe_size_t(j, "k", 7u) == 7u);
    }
}

TEST_CASE("safe_int64 and safe_uint64 reject what they cannot hold", "[json_utils]") {
    using I = std::numeric_limits<std::int64_t>;
    using U = std::numeric_limits<std::uint64_t>;
    struct Signed {
        json value;
        std::int64_t expected;
    };
    const Signed signed_rows[] = {
        {I::max(), I::max()},
        {I::min(), I::min()},
        {"-9007199254740993", -9007199254740993LL},
        {U::max(), -7},
        {1e30, -7},
        {-1e30, -7},
        {std::numeric_limits<double>::quiet_NaN(), -7},
        {std::numeric_limits<double>::infinity(), -7},
        {nullptr, -7},
        {"not-a-number", -7},
        {json::object(), -7},
    };
    for (const Signed& row : signed_rows) {
        INFO(row.value.dump());
        CHECK(ju::safe_int64({{"k", row.value}}, "k", -7) == row.expected);
    }
    CHECK(ju::safe_int64(json::object(), "k", -7) == -7);

    struct Unsigned {
        json value;
        std::uint64_t expected;
    };
    const Unsigned unsigned_rows[] = {
        {U::max(), U::max()},
        {0, 0u},
        {"42", 42u},
        {-1, 5u},
        {-0.5, 5u},
        // std::stoull("-1") answers UINT64_MAX, so the string path looks for a sign.
        {"-1", 5u},
        {"   -42", 5u},
        {1e30, 5u},
        {std::numeric_limits<double>::quiet_NaN(), 5u},
        {std::numeric_limits<double>::infinity(), 5u},
        {nullptr, 5u},
        {"nope", 5u},
        {json::array(), 5u},
    };
    for (const Unsigned& row : unsigned_rows) {
        INFO(row.value.dump());
        CHECK(ju::safe_uint64({{"k", row.value}}, "k", 5u) == row.expected);
    }
    CHECK(ju::safe_uint64(json::object(), "k", 5u) == 5u);

    // On the 32-bit targets a wider value must give the default, not truncate.
    const bool narrow = sizeof(std::size_t) < sizeof(std::uint64_t);
    CHECK(ju::safe_size_t({{"k", U::max()}}, "k", 5u) ==
          (narrow ? std::size_t{5} : std::numeric_limits<std::size_t>::max()));
    CHECK(ju::safe_size_t({{"k", -1}}, "k", 5u) == 5u);
}

namespace {

/// A string no UTF-8 decoder can accept: 0xFF is not a legal lead byte in any
/// position. Free-form text reaching a save path — SSIDs, printer and tool
/// names, file names, macro text, gcode responses — is not validated anywhere,
/// so a byte like this can be sitting in any stored string.
const std::string kInvalidUtf8 = std::string("Voron \xff\xfe 2.4");

} // namespace

TEST_CASE("safe_dump serializes invalid UTF-8 instead of throwing", "[json_utils][safe_dump]") {
    json j = {{"name", kInvalidUtf8}, {"port", 7125}};

    // The default handler is error_handler_t::strict, which is what makes an
    // unguarded save path fatal.
    CHECK_THROWS_AS(j.dump(), nlohmann::json::type_error);

    std::string out;
    REQUIRE_NOTHROW(out = ju::safe_dump(j));

    // The rest of the document survives — that is the whole point of replacing
    // rather than catching.
    json round_trip = json::parse(out);
    CHECK(round_trip["port"] == 7125);
    CHECK(round_trip["name"].get<std::string>().rfind("Voron ", 0) == 0);
    // The offending bytes become U+FFFD, so they are gone from the output.
    CHECK(round_trip["name"].get<std::string>().find('\xff') == std::string::npos);
}

using helix::json_util::nonfinite_literals_to_null;

TEST_CASE("nonfinite_literals_to_null leaves strings alone", "[json_nonfinite]") {
    std::string out;
    CHECK_FALSE(nonfinite_literals_to_null(R"({"NaN": "Infinity -Infinity NaN"})", out));
    REQUIRE(nonfinite_literals_to_null(R"({"s": "a \"NaN\" b", "v": NaN})", out));
    CHECK(out == R"({"s": "a \"NaN\" b", "v": null})");
}
