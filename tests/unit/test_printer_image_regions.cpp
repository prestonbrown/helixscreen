// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_overlay_printer_image_tagger.h"

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/printer_image_regions_test_access.h"
#include "callout_layout.h"
#include "printer_image_regions.h"

#include <cstdint>
#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::settings;

TEST_CASE("parse_image_regions: required, optional and malformed entries",
          "[printer_image][regions]") {
    const auto m = parse_image_regions(R"({
      "full":    {"size": [100, 50], "nozzle": [0.5, 0.2], "part_fan": [0.5, 0.1],
                  "chamber": [0.3, 0.4], "light": [0.2, 0.1], "bed": [[0.2, 0.7], [0.8, 0.7]]},
      "minimal": {"size": [10, 10], "nozzle": [0.5, 0.5], "bed": [[0.1, 0.9], [0.9, 0.9]]},
      "quad":    {"size": [10, 10], "nozzle": [0.5, 0.5],
                  "bed": [[0.1, 0.9], [0.9, 0.9], [0.8, 0.6], [0.2, 0.6]]},
      "bad_quad": {"size": [10, 10], "nozzle": [0.5, 0.5], "bed": [[0.1, 0.9], [0.9, 0.9], [0.8, 0.6]]},
      "no_bed":  {"size": [10, 10], "nozzle": [0.5, 0.5]},
      "bad_pt":  {"size": [10, 10], "nozzle": "x", "bed": [[0.1, 0.9], [0.9, 0.9]]},
      "obj_bed": {"size": [10, 10], "nozzle": [0.5, 0.5],
                  "bed": {"a": [0.1, 0.9], "b": [0.9, 0.9], "c": [0.8, 0.6], "d": [0.2, 0.6]}}
    })");
    REQUIRE(m.count("full") == 1);
    CHECK(m.at("full").src_w == 100);
    CHECK(m.at("full").part_fan.has_value());
    CHECK(m.at("full").bed_right.x == Catch::Approx(0.8f));
    REQUIRE(m.count("minimal") == 1);
    CHECK_FALSE(m.at("minimal").chamber.has_value());
    CHECK_FALSE(m.at("minimal").bed_far.has_value());
    REQUIRE(m.at("quad").bed_far.has_value());
    CHECK(m.at("quad").bed_far->left.x == Catch::Approx(0.2f));
    CHECK(plate_quad(m.at("quad"))[3].y == Catch::Approx(0.6f));
    CHECK(m.count("bad_quad") == 0);
    // An untagged far edge is estimated above the near edge and inside its ends.
    const auto est = plate_quad(m.at("minimal"));
    CHECK(est[2].y < 0.9f);
    CHECK(est[2].x < 0.9f);
    CHECK(est[3].x > 0.1f);
    CHECK(m.count("no_bed") == 0);
    CHECK(m.count("bad_pt") == 0);
    CHECK(m.count("obj_bed") == 0);
}

namespace {

ImageRegions shipped_entry(float nozzle_x) {
    ImageRegions r;
    r.src_w = 1600;
    r.src_h = 800;
    r.nozzle = {nozzle_x, 0.2f};
    r.bed_left = {0.2f, 0.8f};
    r.bed_right = {0.8f, 0.8f};
    return r;
}

void write_user_file(const ConfigDirGuard& cfg, const std::string& text) {
    std::ofstream(cfg.dir / "printer_image_regions.json") << text;
}

std::string read_user_file(const ConfigDirGuard& cfg) {
    std::ifstream f(cfg.dir / "printer_image_regions.json");
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

} // namespace

TEST_CASE("user regions: a user entry overrides the shipped entry for its key and size only",
          "[printer_image][regions][image_tagger]") {
    const ConfigDirGuard cfg("regions_user_override");
    write_user_file(cfg, R"({
      "voron-v2": {"size": [300, 150], "nozzle": [0.9, 0.1], "bed": [[0.1, 0.9], [0.9, 0.9]]},
      "custom:mine": {"size": [300, 200], "nozzle": [0.4, 0.3], "bed": [[0.1, 0.9], [0.9, 0.9]]}
    })");
    const ScopedImageRegions shipped(
        {{"voron-v2", shipped_entry(0.5f)}, {"creality-k1c", shipped_entry(0.6f)}});
    reload_user_image_regions();

    const auto nozzle_x = [](const char* key, int w, int h) {
        const auto* r = lookup_image_regions(key, w, h);
        return r ? r->nozzle.x : -1.0f;
    };
    CHECK(nozzle_x("voron-v2", 300, 150) == Catch::Approx(0.9f));
    CHECK(nozzle_x("creality-k1c", 300, 225) == Catch::Approx(0.6f));
    CHECK(nozzle_x("custom:mine", 300, 200) == Catch::Approx(0.4f));
    CHECK(lookup_image_regions("custom:other", 300, 200) == nullptr);
    CHECK(has_shipped_image_regions("voron-v2"));
    CHECK_FALSE(has_shipped_image_regions("custom:mine"));

    // Tags made on another size fall back to the shipped entry, or to untagged.
    CHECK(nozzle_x("voron-v2", 300, 160) == Catch::Approx(0.5f));
    CHECK(lookup_user_image_regions("voron-v2", 300, 160) == nullptr);
    CHECK(lookup_image_regions("custom:mine", 200, 300) == nullptr);
    CHECK(lookup_user_image_regions("custom:mine", 300, 200) != nullptr);
}

TEST_CASE("ImageTagSession: prompt order, skips, undo", "[printer_image][image_tagger]") {
    ImageTagSession s;
    CHECK_FALSE(s.can_undo());
    enum Op { Tap, Skip, Undo };
    struct Step {
        Op op;
        NormPoint at;
        TagPrompt prompt; // what it asks for next
        bool can_skip;
    };
    using P = TagPrompt;
    const Step steps[] = {
        {Skip, {}, P::Nozzle, false}, // the nozzle is required
        {Tap, {0.5f, 0.2f}, P::PartFan, true},
        {Skip, {}, P::BedLeft, false},
        {Skip, {}, P::BedLeft, false}, // both bed ends are required
        {Tap, {0.2f, 0.8f}, P::BedRight, false},
        {Tap, {0.8f, 0.8f}, P::BedFarRight, true}, // the far edge can be estimated
        {Tap, {0.7f, 0.6f}, P::BedFarLeft, true},
        {Tap, {0.3f, 0.6f}, P::Chamber, true},
        {Undo, {}, P::BedFarLeft, true}, // back one prompt, forgetting its point
        {Tap, {0.25f, 0.6f}, P::Chamber, true},
        {Tap, {0.3f, 0.4f}, P::WindowTopLeft, true},
        // A window is all four corners or none: only the first can be skipped.
        {Tap, {0.1f, 0.1f}, P::WindowTopRight, false},
        {Skip, {}, P::WindowTopRight, false},
        {Undo, {}, P::WindowTopLeft, true},
        {Skip, {}, P::Light, true},
        {Undo, {}, P::WindowTopLeft, true}, // back over the whole skipped window
        {Skip, {}, P::Light, true},
        {Skip, {}, P::Done, false},
    };
    CHECK(s.prompt() == P::Nozzle);
    int at = 0;
    for (const auto& step : steps) {
        CAPTURE(at++);
        const auto before = s.prompt();
        if (step.op == Tap) {
            s.tap(step.at);
        } else if (step.op == Undo) {
            s.undo();
        } else {
            CHECK(s.skip() == (step.prompt != before));
        }
        REQUIRE(s.prompt() == step.prompt);
        CHECK(s.can_skip() == step.can_skip);
    }
    CHECK(s.done());

    const auto r = s.regions(300, 200);
    CHECK(r.src_w == 300);
    CHECK(r.src_h == 200);
    CHECK(r.nozzle.x == Catch::Approx(0.5f));
    CHECK(r.bed_right.x == Catch::Approx(0.8f));
    REQUIRE(r.bed_far.has_value());
    CHECK(r.bed_far->right.x == Catch::Approx(0.7f));
    CHECK(r.bed_far->left.x == Catch::Approx(0.25f));
    CHECK_FALSE(r.part_fan.has_value());
    REQUIRE(r.chamber.has_value());
    CHECK(r.chamber->y == Catch::Approx(0.4f));
    CHECK_FALSE(r.light.has_value());
    CHECK(r.windows.empty());

    // Undo from the end, past a skip, returns to that prompt.
    s.undo();
    CHECK(s.prompt() == TagPrompt::Light);
    s.tap({0.1f, 0.1f});
    CHECK(s.regions(300, 200).light.has_value());

    // Corners tapped out of order still make one window; three corners on a line make none.
    s.undo();
    s.undo();
    REQUIRE(s.prompt() == TagPrompt::WindowTopLeft);
    for (const NormPoint p : {NormPoint{0.1f, 0.1f}, NormPoint{0.9f, 0.9f}, NormPoint{0.9f, 0.1f},
                              NormPoint{0.1f, 0.9f}})
        s.tap(p);
    const auto w = s.regions(300, 200).windows;
    REQUIRE(w.size() == 1);
    CHECK(w[0][0].x == Catch::Approx(0.1f));
    CHECK(w[0][0].y == Catch::Approx(0.1f));
    CHECK(w[0][2].x == Catch::Approx(0.9f));
    CHECK(w[0][2].y == Catch::Approx(0.9f));
    s.undo();
    s.tap({0.5f, 0.1f});
    CHECK(s.regions(300, 200).windows.empty());
}

TEST_CASE("user regions: save writes the entry, reset removes only its key",
          "[printer_image][regions][image_tagger]") {
    const ConfigDirGuard cfg("regions_user_save");
    const ScopedImageRegions shipped({{"voron-v2", shipped_entry(0.5f)}});

    ImageTagSession s;
    s.tap({0.5f, 0.25f});
    s.tap({0.5f, 0.125f});
    s.tap({0.25f, 0.75f});
    s.tap({0.75f, 0.75f});
    s.tap({0.625f, 0.5f});
    s.tap({0.375f, 0.5f});
    s.skip();
    for (const NormPoint p : {NormPoint{0.125f, 0.125f}, NormPoint{0.875f, 0.125f},
                              NormPoint{0.875f, 0.875f}, NormPoint{0.125f, 0.875f}})
        s.tap(p);
    s.tap({0.375f, 0.125f});
    REQUIRE(s.done());
    REQUIRE(save_user_image_regions("custom:mine", s.regions(300, 200)));
    REQUIRE(save_user_image_regions("voron-v2", s.regions(300, 150)));

    const auto doc = nlohmann::json::parse(read_user_file(cfg));
    CHECK(doc["custom:mine"] == nlohmann::json::parse(R"({"size": [300, 200], "nozzle": [0.5, 0.25],
                                    "part_fan": [0.5, 0.125], "light": [0.375, 0.125],
                                    "bed": [[0.25, 0.75], [0.75, 0.75], [0.625, 0.5], [0.375, 0.5]],
                                    "windows": [[[0.125, 0.125], [0.875, 0.125], [0.875, 0.875], [0.125, 0.875]]]})"));
    // The file reads back through the same parser as regions.json.
    CHECK(parse_image_regions(read_user_file(cfg)).size() == 2);
    auto with_cutout = s.regions(300, 200);
    with_cutout.cutouts.push_back({{{0.2f, 0.3f}, {0.3f, 0.3f}, {0.3f, 0.4f}, {0.2f, 0.4f}}});
    REQUIRE(save_user_image_regions("custom:mine", with_cutout));
    const auto back = parse_image_regions(read_user_file(cfg)).at("custom:mine");
    REQUIRE(back.windows.size() == 1);
    CHECK(back.windows[0][2].y == Catch::Approx(0.875f));
    REQUIRE(back.cutouts.size() == 1);
    CHECK(back.cutouts[0][1].x == Catch::Approx(0.3f));
    // The saved tags take effect without a reload.
    const auto* v2 = lookup_image_regions("voron-v2", 300, 150);
    REQUIRE(v2 != nullptr);
    CHECK(v2->part_fan.has_value());

    REQUIRE(reset_user_image_regions("voron-v2"));
    const auto after = nlohmann::json::parse(read_user_file(cfg));
    CHECK_FALSE(after.contains("voron-v2"));
    CHECK(after.contains("custom:mine"));
    // Back to the shipped points.
    v2 = lookup_image_regions("voron-v2", 300, 150);
    REQUIRE(v2 != nullptr);
    CHECK(v2->nozzle.x == Catch::Approx(0.5f));
    CHECK_FALSE(v2->part_fan.has_value());
    CHECK(lookup_image_regions("custom:mine", 300, 200) != nullptr);

    // A fresh load reads the same state back from disk.
    unload_image_regions();
    CHECK(lookup_user_image_regions("voron-v2", 300, 150) == nullptr);
    CHECK(lookup_user_image_regions("custom:mine", 300, 200) != nullptr);
}

// A re-cropped PNG silently shifts every tagged point; this names the image to re-tag.
TEST_CASE("regions.json: every entry's size matches its source PNG", "[printer_image][regions]") {
    std::ifstream f("assets/images/printers/regions.json");
    REQUIRE(f.good());
    const std::string text((std::istreambuf_iterator<char>(f)), {});
    const auto m = parse_image_regions(text);
    REQUIRE(m.size() >= 13);
    for (const auto& [name, r] : m) {
        std::ifstream png("assets/images/printers/" + name + ".png", std::ios::binary);
        INFO(name << ": PNG missing or re-sized; re-tag it with tools/printer-regions-tagger.html");
        REQUIRE(png.good());
        unsigned char hdr[24] = {};
        png.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        const auto be32 = [&](int o) {
            return (uint32_t(hdr[o]) << 24) | (uint32_t(hdr[o + 1]) << 16) |
                   (uint32_t(hdr[o + 2]) << 8) | uint32_t(hdr[o + 3]);
        };
        CHECK(int(be32(16)) == r.src_w);
        CHECK(int(be32(20)) == r.src_h);
    }
}

namespace {

constexpr const char* kUserTags = R"({
  "voron-v2": {"size": [300, 150], "nozzle": [0.9, 0.1], "bed": [[0.1, 0.9], [0.9, 0.9]]}
})";

ImageRegions user_entry(float nozzle_x) {
    ImageRegions r = shipped_entry(nozzle_x);
    r.src_w = 300;
    r.src_h = 150;
    return r;
}

} // namespace

TEST_CASE("user regions: a failed write leaves the saved tags in effect",
          "[printer_image][regions][image_tagger]") {
    const ConfigDirGuard cfg("regions_user_write_fails");
    write_user_file(cfg, kUserTags);
    const ScopedImageRegions shipped({{"voron-v2", shipped_entry(0.5f)}});
    reload_user_image_regions();
    REQUIRE(lookup_user_image_regions("voron-v2", 300, 150) != nullptr);

    // A directory where the file goes: the rename over it fails, even as root.
    const auto file = cfg.dir / "printer_image_regions.json";
    std::filesystem::remove(file);
    std::filesystem::create_directories(file / "keep");

    CHECK_FALSE(save_user_image_regions("voron-v2", user_entry(0.2f)));
    const auto* v2 = lookup_image_regions("voron-v2", 300, 150);
    REQUIRE(v2 != nullptr);
    CHECK(v2->nozzle.x == Catch::Approx(0.9f));

    CHECK_FALSE(save_user_image_regions("custom:new", user_entry(0.2f)));
    CHECK(lookup_user_image_regions("custom:new", 300, 150) == nullptr);

    CHECK_FALSE(reset_user_image_regions("voron-v2"));
    v2 = lookup_image_regions("voron-v2", 300, 150);
    REQUIRE(v2 != nullptr);
    CHECK(v2->nozzle.x == Catch::Approx(0.9f));
}

TEST_CASE("user regions: a file that does not parse is moved aside and tagging carries on",
          "[printer_image][regions][image_tagger]") {
    const ConfigDirGuard cfg("regions_user_unparseable");
    const auto bad = cfg.dir / "printer_image_regions.json.bad";
    const auto read_bad = [&] {
        std::ifstream f(bad);
        return std::string((std::istreambuf_iterator<char>(f)), {});
    };
    const ScopedImageRegions shipped({{"voron-v2", shipped_entry(0.5f)}});
    std::ofstream(bad) << "an older bad file";

    for (const std::string original :
         {std::string("{\"voron-v2\": {\"size\": [300, 150], oops"), std::string()}) {
        INFO("original: '" << original << "'");
        write_user_file(cfg, original);
        reload_user_image_regions();

        CHECK(lookup_user_image_regions("voron-v2", 300, 150) == nullptr);
        CHECK(read_bad() == original);
        REQUIRE(save_user_image_regions("custom:mine", user_entry(0.2f)));
        CHECK(lookup_user_image_regions("custom:mine", 300, 150) != nullptr);
        CHECK(parse_image_regions(read_user_file(cfg)).count("custom:mine") == 1);
    }
}

TEST_CASE("user regions: a bad file that cannot be moved aside is never overwritten",
          "[printer_image][regions][image_tagger]") {
    const ConfigDirGuard cfg("regions_user_unmovable");
    // A non-empty directory where the .bad file goes: neither remove nor rename gets past it.
    std::filesystem::create_directories(cfg.dir / "printer_image_regions.json.bad" / "keep");
    const std::string garbage = "not json";
    write_user_file(cfg, garbage);
    const ScopedImageRegions shipped({{"voron-v2", shipped_entry(0.5f)}});
    reload_user_image_regions();

    CHECK_FALSE(save_user_image_regions("custom:mine", user_entry(0.2f)));
    CHECK(lookup_user_image_regions("custom:mine", 300, 150) == nullptr);
    CHECK(read_user_file(cfg) == garbage);
}
