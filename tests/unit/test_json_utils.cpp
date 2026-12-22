// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "json_utils.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using nlohmann::json;

namespace ju = helix::json_util;

TEST_CASE("safe_string and safe_int read a field or give the default", "[json_utils]") {
    struct Row {
        const char* name;
        json value;
        const char* text; ///< safe_string(…, "d")
        int number;       ///< safe_int(…, -1)
    };
    const Row rows[] = {
        {"string", "PLA Red", "PLA Red", -1},
        {"empty string", "", "", -1},
        {"null", nullptr, "d", -1},
        {"int", 42, "d", 42},
        {"float truncates", 3.7, "d", 3},
        {"numeric string", "-42", "-42", -42},
        // std::stoi rules: the leading digits count.
        {"leading digits", "3d-fuel_pla+_almond", "3d-fuel_pla+_almond", 3},
        {"INT_MAX", std::numeric_limits<int>::max(), "d", std::numeric_limits<int>::max()},
        {"INT_MIN", std::numeric_limits<int>::min(), "d", std::numeric_limits<int>::min()},
        {"above int", std::int64_t{5000000000}, "d", -1},
        {"below int", std::int64_t{-5000000000}, "d", -1},
        {"out-of-range string", "99999999999999999999", "99999999999999999999", -1},
        {"NaN", std::numeric_limits<double>::quiet_NaN(), "d", -1},
        {"infinity", std::numeric_limits<double>::infinity(), "d", -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const json j = {{"k", row.value}};
        CHECK(ju::safe_string(j, "k", "d") == row.text);
        CHECK(ju::safe_int(j, "k", -1) == row.number);
    }
    CHECK(ju::safe_string(json::object(), "k", "d") == "d");
    CHECK(ju::safe_int(json::object(), "k", -1) == -1);
}

TEST_CASE("safe_float and safe_double read a finite number or give the default", "[json_utils]") {
    struct Row {
        const char* name;
        json value;
        double expected;
    };
    const Row rows[] = {
        {"number", 1000.5, 1000.5},
        {"numeric string", "1.25", 1.25},
        {"null", nullptr, -1.0},
        {"words", "unknown", -1.0},
        {"inf string", "inf", -1.0},
        {"NaN", std::numeric_limits<double>::quiet_NaN(), -1.0},
        {"infinity", std::numeric_limits<double>::infinity(), -1.0},
        {"negative infinity", -std::numeric_limits<double>::infinity(), -1.0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const json j = {{"k", row.value}};
        CHECK(ju::safe_float(j, "k", -1.0f) == static_cast<float>(row.expected));
        CHECK(ju::safe_double(j, "k", -1.0) == row.expected);
    }
    CHECK(ju::safe_float(json::object(), "k", -1.0f) == -1.0f);
}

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

TEST_CASE("safe_bool coerces only booleans, finite numbers and the listed spellings",
          "[json_utils]") {
    struct Row {
        json value;
        std::optional<bool> expected; ///< nullopt: the caller's default comes back
    };
    std::vector<Row> rows = {
        {true, true},
        {false, false},
        {0, false},
        {1, true},
        {-3, true},
        {0.0, false},
        {0.5, true},
        // Klipper publishes filament_detected as null before the sensor's first read.
        {nullptr, std::nullopt},
        {std::numeric_limits<double>::quiet_NaN(), std::nullopt},
        {std::numeric_limits<double>::infinity(), std::nullopt},
        {json::object(), std::nullopt},
        {json::array({1}), std::nullopt},
    };
    for (const char* s : {"true", "TRUE", "True", "1", "yes", "YES", "on", "On"}) {
        rows.push_back({s, true});
    }
    for (const char* s : {"false", "FALSE", "False", "0", "no", "NO", "off", "Off"}) {
        rows.push_back({s, false});
    }
    // A naive !empty() reads any of these as true.
    for (const char* s : {"maybe", "enabled", "null", "2", "-1", "", "  "}) {
        rows.push_back({s, std::nullopt});
    }
    for (const Row& row : rows) {
        INFO(row.value.dump());
        const json j = {{"k", row.value}};
        CHECK(ju::safe_bool(j, "k", true) == row.expected.value_or(true));
        CHECK(ju::safe_bool(j, "k", false) == row.expected.value_or(false));
    }
    CHECK(ju::safe_bool(json::object(), "k", true));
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
// A method callback is handed the whole JSON-RPC message; the payload is a one-element params
// array.
TEST_CASE("notification_payload finds only an object inside a params array",
          "[json_utils][notification]") {
    const json msg = json::parse(R"({"params":[{"action":"finished"}]})");
    REQUIRE(ju::notification_payload(msg) != nullptr);
    CHECK(ju::notification_action(msg) == "finished");

    struct Row {
        const char* frame;
        bool has_payload;
    };
    const Row rows[] = {
        {R"({"method":"x"})", false},
        {R"({"params":[]})", false},
        {R"({"params":{"action":"finished"}})", false},
        {R"({"params":[7]})", false},
        {R"({"params":[{"job":{}}]})", true},
        {R"({"params":[{"action":null}]})", true},
    };
    for (const Row& row : rows) {
        INFO(row.frame);
        const json frame = json::parse(row.frame);
        CHECK((ju::notification_payload(frame) != nullptr) == row.has_payload);
        CHECK(ju::notification_action(frame).empty());
    }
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

TEST_CASE("safe_dump keeps dump()'s content and indent on valid input", "[json_utils][safe_dump]") {
    const json j = {{"name", "Vorön ünicode ✓"}, {"nested", {{"a", 1}, {"b", {1, 2}}}}};
    CHECK(ju::safe_dump(j) == j.dump());
    CHECK(ju::safe_dump(j, 2) == j.dump(2));
}

TEST_CASE("dump() escapes multi-byte UTF-8 through the real decoder table",
          "[json_utils][safe_dump]") {
    // The DFA every dump() walks its strings with is a 400-entry table declared
    // as a function-local static inside a template, which the compiler emits as
    // a STB_GNU_UNIQUE symbol. A linker that drops that symbol leaves the
    // reference to it resolving to the image base, so the decoder indexes the
    // ELF header: the link is silent, the binary runs, and every string it
    // serializes comes out mis-escaped (prestonbrown/helixscreen#1584).
    //
    // So these expectations are absolute rather than dump() compared against
    // dump(). Both sides of such a comparison read the same table and agree
    // with each other whatever it holds. The invalid-UTF-8 case above reaches a
    // wrong table only by aborting inside a JSON_ASSERT, which names nothing and
    // is a plain assert(), so under NDEBUG the mis-escaping is silent.
    // ensure_ascii is what forces the multi-byte path; with it off the bytes are
    // copied through unexamined.
    CHECK(json("\xC3\xA9").dump(-1, ' ', true) == "\"\\u00e9\"");                // U+00E9 é
    CHECK(json("\xE2\x82\xAC").dump(-1, ' ', true) == "\"\\u20ac\"");            // U+20AC €
    CHECK(json("\xF0\x9F\x98\x80").dump(-1, ' ', true) == "\"\\ud83d\\ude00\""); // U+1F600

    // The reject state has to be reachable too, or safe_dump()'s replacement
    // handler has nothing to act on: 0xFF is a legal byte in no position.
    CHECK_THROWS_AS(json("\xff").dump(-1, ' ', true), nlohmann::json::type_error);
}

TEST_CASE("as_* read a value in hand and never throw", "[json_utils]") {
    const json arr = json::parse(R"([12, "7", "12abc", null, true, "x", 5000000000, 2.5])");
    CHECK(ju::as_int(arr[0]) == 12);
    CHECK(ju::as_int(arr[1]) == 7);
    CHECK(ju::as_int(arr[2]) == 12); // std::stoi rules: trailing text ignored
    CHECK(ju::as_int(arr[3], -1) == -1);
    CHECK(ju::as_int(arr[5], -1) == -1);
    CHECK(ju::as_int(arr[6], -1) == -1);
    CHECK(ju::as_int64(arr[6]) == 5000000000LL);
    CHECK(ju::as_double(arr[7]) == 2.5);
    CHECK(ju::as_string(arr[0], "d") == "d");
    CHECK(ju::as_string(arr[0], "d", true) == "12");
    CHECK(ju::as_bool(arr[4]) == true);
    CHECK(ju::as_bool(arr[3], true) == true);
}

TEST_CASE("find_object find_array and find_path accept only the container they name",
          "[json_utils]") {
    json j = {{"o", {{"inner", {{"leaf", 3}}}}}, {"a", json::array({1})}, {"n", 4}};
    REQUIRE(ju::find_object(j, "o") == &j["o"]);
    CHECK(ju::find_object(j, "a") == nullptr);
    CHECK(ju::find_object(j, "missing") == nullptr);
    REQUIRE(ju::find_array(j, "a") == &j["a"]);
    CHECK(ju::find_array(j, "o") == nullptr);
    CHECK(ju::find_array(json::array({1}), "a") == nullptr);

    CHECK(ju::find_path(j, "o", "inner", "leaf") == &j["o"]["inner"]["leaf"]);
    CHECK(ju::find_path(j, "o", "inner") == &j["o"]["inner"]);
    CHECK(ju::find_path(j, "n") == &j["n"]);
    CHECK(ju::find_path(j, "o", "missing", "leaf") == nullptr);
    // A step through a non-object stops the walk, whatever its keys spell.
    CHECK(ju::find_path(j, "n", "leaf") == nullptr);
    CHECK(ju::find_path(j, "a", "0") == nullptr);
}

// read_field / read_integer_field: strict readers, nullopt on any mismatch

TEST_CASE("read_field reads only the asked type", "[json_utils]") {
    json j = {{"s", ""}, {"b", true}, {"i", 7}, {"f", -2.75}, {"null", nullptr}};
    CHECK(ju::read_field<std::string>(j, "s") == std::optional<std::string>(""));
    CHECK(ju::read_field<bool>(j, "b") == std::optional<bool>(true));
    CHECK(ju::read_field<int>(j, "f") == std::optional<int>(-2)); // truncates
    CHECK(ju::read_field<double>(j, "i") == std::optional<double>(7.0));
    CHECK_FALSE(ju::read_field<int>(json{{"s", "5"}}, "s").has_value());
    CHECK_FALSE(ju::read_field<bool>(j, "i").has_value());
    CHECK_FALSE(ju::read_field<std::string>(j, "null").has_value());
    CHECK_FALSE(ju::read_field<int>(j, "missing").has_value());
    CHECK_FALSE(ju::read_field<int>(json::array({1}), "i").has_value());
    CHECK(ju::read_integer_field(j, "i") == std::optional<int>(7));
    CHECK_FALSE(ju::read_integer_field(j, "f").has_value());
    CHECK_FALSE(ju::read_integer_field(j, "b").has_value());
}

TEST_CASE("read_integer refuses an integer an int cannot hold rather than wrapping it",
          "[json_utils]") {
    CHECK(ju::read_integer(json(2147483647)) == std::optional<int>(2147483647));
    CHECK(ju::read_integer(json(-2147483647 - 1)) == std::optional<int>(-2147483647 - 1));
    CHECK_FALSE(ju::read_integer(json(2147483648LL)).has_value());
    CHECK_FALSE(ju::read_integer(json(-2147483649LL)).has_value());
    // 2^32 + 1: wraps to 1 when narrowed.
    CHECK_FALSE(ju::read_integer(json::parse("4294967297")).has_value());
    CHECK_FALSE(ju::read_integer(json::parse("18446744073709551615")).has_value());
}

TEST_CASE("string_array builds an array of the names, in order", "[json_utils]") {
    CHECK(ju::string_array({"state", "", "state"}).dump() == R"(["state","","state"])");
    CHECK(ju::string_array({"settings"}).dump() == R"(["settings"])");
    CHECK(ju::string_array(std::vector<std::string>{"b", "a"}) == json::array({"b", "a"}));
    CHECK(ju::string_array({}).dump() == "[]");
    CHECK(ju::string_array(std::vector<std::string>{}).dump() == "[]");
}

TEST_CASE("null_object and the params wrappers build the subscription shapes",
          "[json_utils][null_object]") {
    CHECK(ju::null_object({"webhooks", "a toolhead", "webhooks"}).dump() ==
          R"({"a toolhead":null,"webhooks":null})");
    CHECK(ju::null_object(std::vector<std::string>{"AFC", "AFC_hub 1"}) ==
          json{{"AFC", nullptr}, {"AFC_hub 1", nullptr}});
    CHECK(ju::null_object({}).dump() == "{}");
    CHECK(ju::null_object(std::vector<std::string>{}).dump() == "{}");
    CHECK(ju::objects_params(json{{"extruder", {"target"}}}).dump() ==
          R"({"objects":{"extruder":["target"]}})");
    CHECK(ju::configfile_params({"config", "settings"}).dump() ==
          R"({"objects":{"configfile":["config","settings"]}})");
}

TEST_CASE("ObjectBuilder keeps each value's JSON type", "[json_utils][builder]") {
    const std::string vendor = "Snapmaker";
    const char* absent = nullptr;
    const long long big = 1'700'000'000'000LL;
    ju::ObjectBuilder b;
    CHECK(b.build().dump() == "{}");
    b.add("vendor", vendor)
        .add("text", "true")
        .add("on", true)
        .add("alpha", 255)
        .add("ratio", 0.5)
        // long and long long are distinct types on every target.
        .add("big", std::int64_t{big})
        .add("ll", big)
        .add("explicit", nullptr)
        .add("absent", absent)
        .add_strings("colors", {"FF0000", "00FF00"})
        .add_strings("none", {})
        .add("nested", json{{"k", nullptr}});
    CHECK(b.build().dump() ==
          R"({"absent":null,"alpha":255,"big":1700000000000,"colors":["FF0000","00FF00"],)"
          R"("explicit":null,"ll":1700000000000,"nested":{"k":null},"none":[],"on":true,)"
          R"("ratio":0.5,"text":"true","vendor":"Snapmaker"})");
    // build() leaves the builder empty.
    CHECK(b.build().dump() == "{}");
}

TEST_CASE("for_each and any visit in order, stop early, and skip other types",
          "[json_utils][for_each]") {
    std::string seen;
    const json obj = {{"c", nullptr}, {"a", 1}, {"b", 2}};
    ju::for_each_member(obj, [&](const std::string& key, const json& value) {
        seen += key;
        CHECK(&value == &obj[key]);
    });
    CHECK(seen == "abc");

    seen.clear();
    CHECK(ju::any_member(obj, [&](const std::string& key, const json&) {
        seen += key;
        return key == "b";
    }));
    CHECK(seen == "ab");

    seen.clear();
    const auto stop_at_two = [&](const json& e) {
        seen += e.dump();
        return e == 2;
    };
    CHECK(ju::any_element(json::array({1, 2, 3}), stop_at_two));
    CHECK_FALSE(ju::any_element(json::array({1, 3}), stop_at_two));
    CHECK(seen == "1213");

    seen.clear();
    ju::for_each_element(json::array({"x", 2, nullptr}), [&](const json& e) { seen += e.dump(); });
    CHECK(seen == "\"x\"2null");

    // The wrong container type is visited zero times.
    int calls = 0;
    ju::for_each_member(json::array({1}), [&](const std::string&, const json&) { ++calls; });
    ju::for_each_element(json{{"a", 1}}, [&](const json&) { ++calls; });
    CHECK_FALSE(
        ju::any_member(json::array({"b"}), [](const std::string&, const json&) { return true; }));
    CHECK_FALSE(ju::any_element(json(2), stop_at_two));
    CHECK(calls == 0);
}

TEST_CASE("for_each on a mutable container changes values in place", "[json_utils][for_each]") {
    json obj = {{"a", 1}, {"b", {{"n", 2}}}};
    ju::for_each_member(obj, [](const std::string& key, json& value) { value = key + "!"; });
    CHECK(obj == json{{"a", "a!"}, {"b", "b!"}});

    json arr = json::array({1, "x"});
    ju::for_each_element(arr, [](json& e) { e = 0; });
    CHECK(arr == json::array({0, 0}));

    ju::for_each_member(arr, [](const std::string&, json& v) { v = 1; });
    ju::for_each_element(obj, [](json& e) { e = 1; });
    CHECK(arr == json::array({0, 0}));
    CHECK(obj == json{{"a", "a!"}, {"b", "b!"}});
}

TEST_CASE("has_member and find_member see any value of an object member only",
          "[json_utils][has_member]") {
    json obj = {{"null_value", nullptr}, {"zero", 0}, {"nested", {{"a", 1}}}};
    CHECK(ju::has_member(obj, "null_value"));
    CHECK(ju::has_member(obj, std::string("nested")));
    CHECK_FALSE(ju::has_member(obj, "a"));
    CHECK_FALSE(ju::has_member(json::array({"a"}), "a"));
    CHECK_FALSE(ju::has_member(json(nullptr), "a"));

    const json& as_const = obj;
    CHECK(ju::find_member(as_const, "zero") == &obj["zero"]);
    json* found = ju::find_member(obj, "zero");
    REQUIRE(found != nullptr);
    *found = 2;
    CHECK(obj["zero"] == 2);
    CHECK(ju::find_member(obj, "missing") == nullptr);
}
