// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "callout_layout.h"
#include "callout_presenter.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
// 800x480 2x2 widget: 160x160 container, K1C aspect (1601x1204).
CalloutLayoutInput base() {
    CalloutLayoutInput in;
    in.area_w = 160;
    in.area_h = 140;
    in.image_w = 1601;
    in.image_h = 1204;
    in.tagged = true;
    in.chip_h = 18;
    in.gap = 4;
    in.min_line = 8;
    return in;
}

// TEST_MIRROR_OK: find() looks a chip up in a CalloutLayout; it shares only its name with
// platform_table::find()
const CalloutChipOut* find(const CalloutLayout& l, CalloutKind k) {
    for (const auto& c : l.chips)
        if (c.kind == k)
            return &c;
    return nullptr;
}

bool overlaps(const CalloutRect& a, const CalloutRect& b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

bool inside(const CalloutRect& r, int w, int h) {
    return r.x >= 0 && r.y >= 0 && r.x + r.w <= w && r.y + r.h <= h;
}

// K1C in a 4x2 widget at 800x480: 320x140 container, fitted image 186 wide.
CalloutLayoutInput wide() {
    auto in = base();
    in.area_w = 320;
    in.area_h = 140;
    in.budget = {{CalloutKind::Nozzle, 70, NormPoint{0.51f, 0.28f}},
                 {CalloutKind::Bed, 70, NormPoint{0.46f, 0.57f}},
                 {CalloutKind::Fan, 45, NormPoint{0.49f, 0.21f}},
                 {CalloutKind::Chamber, 70, NormPoint{0.31f, 0.38f}}};
    in.active = in.budget;
    return in;
}
// wide() in an area 193 wide with 110px chips: one column (122px) leaves the
// picture less than the shrink limit allows. The compact chips stand 60px tall,
// too tall to stack in a column or to fit a band above or below.
CalloutLayoutInput wide_past_limit() {
    auto in = wide();
    in.area_w = 193;
    for (auto* v : {&in.budget, &in.active})
        for (auto& c : *v) {
            if (c.kind != CalloutKind::Fan)
                c.w = 110;
            c.w_compact = 40;
            c.h_compact = 60;
        }
    const int ref = helix::callout::detail::column_ref_extent(in, true);
    const int min_extent = ref - ref * helix::callout::detail::kMaxImageShrinkPctOneSide / 100;
    REQUIRE(in.area_w - (110 + in.gap + in.min_line) < min_extent);
    return in;
}
CalloutLayoutInput bands() {
    CalloutLayoutInput in;
    in.area_w = 342;
    in.area_h = 270;
    in.image_w = 645;
    in.image_h = 908;
    in.tagged = true;
    in.chip_h = 22;
    in.gap = 4;
    in.min_line = 8;
    return in;
}

bool left_of_image(const CalloutLayout& l, const CalloutChipOut& c) {
    return c.rect.x + c.rect.w <= l.image.x;
}

// A Voron 2.4 picture in a 6x8 home tile at 800x480: a 318x410 area the picture
// fills edge to edge, so a column of full chips (130 wide) would take 45% of it.
CalloutLayoutInput voron_6x8() {
    CalloutLayoutInput in;
    in.area_w = 318;
    in.area_h = 410;
    in.image_w = 710;
    in.image_h = 923;
    in.tagged = true;
    in.chip_h = 30;
    in.compact_chip_h = 26;
    in.gap = 5;
    in.min_line = 10;
    const auto chip = [](CalloutKind k, int w, int w_compact, NormPoint at) {
        CalloutChipIn c{k, w, at};
        c.w_compact = w_compact;
        return c;
    };
    in.budget = {chip(CalloutKind::Nozzle, 130, 83, {0.448f, 0.612f}),
                 chip(CalloutKind::Bed, 130, 83, {0.48f, 0.67f}),
                 chip(CalloutKind::Chamber, 130, 83, {0.224f, 0.361f}),
                 chip(CalloutKind::Fan, 85, 57, {0.441f, 0.569f}),
                 chip(CalloutKind::Light, 32, 32, {0.822f, 0.157f})};
    in.active = in.budget;
    return in;
}

// How good a layout is, worst first: chips over or under the picture, chips at
// its edges, a compact column, full chips with leaders beside it. A column has
// every chip in one right-hand column with a leader; the Voron's chamber point
// sends an edge chip to the left.
int mode_rank(const CalloutLayout& l) {
    switch (l.mode) {
    case CalloutMode::ImageOnly:
    case CalloutMode::Docked:
        return 0;
    case CalloutMode::Pinned:
        return 1;
    case CalloutMode::Staggered: {
        const bool column = std::all_of(l.chips.begin(), l.chips.end(), [&](const auto& c) {
            return c.has_line && c.rect.x + c.rect.w == l.chips[0].rect.x + l.chips[0].rect.w;
        });
        return column ? 3 : 2;
    }
    case CalloutMode::BothSides:
    case CalloutMode::OneSide:
    case CalloutMode::RowBelow:
        return 4;
    }
    return 0;
}

// Grows the Voron tile one pixel at a time along one axis: the layout never
// falls to a worse mode, and in the same mode the picture never shrinks.
// fit_image() floors the side it derives from the other, so one picture
// reached by its width and by its height differs by up to kRound pixels.
constexpr int kRound = 2;
void check_growth_never_worsens(bool grow_height, int fixed, int from, int to) {
    helix::test::SampleChecks samples;
    std::optional<CalloutLayout> prev;
    for (int n = from; n <= to; ++n) {
        auto in = voron_6x8();
        (grow_height ? in.area_h : in.area_w) = n;
        (grow_height ? in.area_w : in.area_h) = fixed;
        const auto l = compute_callout_layout(in);
        if (prev) {
            const std::string at = (grow_height ? "h " : "w ") + std::to_string(n);
            const bool same = mode_rank(l) == mode_rank(*prev);
            SAMPLE_REQUIRE(samples, mode_rank(l) >= mode_rank(*prev), at);
            SAMPLE_REQUIRE(samples, (!same || l.image.w + kRound >= prev->image.w), at);
            SAMPLE_REQUIRE(samples, (!same || l.image.h + kRound >= prev->image.h), at);
        }
        prev = l;
    }
    samples.done(3 * size_t(to - from));
}
long cross(CalloutPoint o, CalloutPoint a, CalloutPoint b) {
    return long(a.x - o.x) * (b.y - o.y) - long(a.y - o.y) * (b.x - o.x);
}

bool segments_cross(CalloutPoint a, CalloutPoint b, CalloutPoint c, CalloutPoint d) {
    const long d1 = cross(a, b, c), d2 = cross(a, b, d), d3 = cross(c, d, a), d4 = cross(c, d, b);
    return ((d1 > 0) != (d2 > 0)) && d1 != 0 && d2 != 0 && ((d3 > 0) != (d4 > 0)) && d3 != 0 &&
           d4 != 0;
}

/// The crossing pieces of two chips' two-segment leaders.
bool leaders_cross(const CalloutChipOut& a, const CalloutChipOut& b) {
    const CalloutPoint pa[] = {
        {a.line_x0, a.line_y0}, {a.line_xm, a.line_ym}, {a.line_x1, a.line_y1}};
    const CalloutPoint pb[] = {
        {b.line_x0, b.line_y0}, {b.line_xm, b.line_ym}, {b.line_x1, b.line_y1}};
    for (int s = 0; s < 2; ++s)
        for (int t = 0; t < 2; ++t)
            if (segments_cross(pa[s], pa[s + 1], pb[t], pb[t + 1]))
                return true;
    return false;
}

/// Chips the print status tile shows at once, with sizes from its chip style.
struct ChipSet {
    const char* name;
    int chip_h, two_line_h, gap, min_line, edge_pad;
    int heater_w, fan_w, speed_w;
    bool extras_expendable; // hotend fan, aux fan and speed/flow give way first
    std::vector<std::pair<int, int>> tiles;
};

CalloutLayoutInput tile_input(const ChipSet& set, const ImageRegions& r, int w, int h) {
    CalloutLayoutInput in;
    in.area_w = w;
    in.area_h = h;
    in.image_w = r.src_w;
    in.image_h = r.src_h;
    in.tagged = true;
    in.chip_h = set.chip_h;
    in.gap = set.gap;
    in.min_line = set.min_line;
    in.edge_pad = set.edge_pad;
    for (const auto k :
         {CalloutKind::Nozzle, CalloutKind::Fan, CalloutKind::HotendFan, CalloutKind::Bed,
          CalloutKind::Chamber, CalloutKind::Light, CalloutKind::AuxFan, CalloutKind::SpeedFlow}) {
        // A part this printer lacks has no chip; aux fan and speed/flow name none.
        const auto anchor = region_anchor(r, k);
        if (!anchor && k != CalloutKind::AuxFan && k != CalloutKind::SpeedFlow)
            continue;
        const bool heater =
            k == CalloutKind::Nozzle || k == CalloutKind::Bed || k == CalloutKind::Chamber;
        const bool extra =
            k == CalloutKind::HotendFan || k == CalloutKind::AuxFan || k == CalloutKind::SpeedFlow;
        CalloutChipIn c{k, heater ? set.heater_w : set.fan_w, anchor,
                        extra && set.extras_expendable};
        if (k == CalloutKind::SpeedFlow) {
            c.w = set.speed_w;
            c.h = set.two_line_h;
        }
        c.w_compact = c.w * 2 / 3;
        in.budget.push_back(c);
    }
    in.active = in.budget;
    return in;
}

} // namespace

TEST_CASE("every printer picture at every tile size: chips inside, apart, leaders clear",
          "[printer_image][callout_layout]") {
    std::ifstream f("assets/images/printers/regions.json");
    REQUIRE(f.good());
    const auto all = parse_image_regions(std::string((std::istreambuf_iterator<char>(f)), {}));
    REQUIRE(all.size() > 50);
    const ChipSet sets[] = {
        {"one-line",
         22,
         0,
         4,
         8,
         0,
         60,
         60,
         60,
         false,
         {{342, 270}, {318, 410}, {219, 313}, {240, 480}, {600, 300}}},
        {"800x480", 30, 52, 5, 10, 17, 152, 109, 127, true, {{325, 265}, {480, 420}, {640, 300}}},
        {"480x272", 22, 34, 2, 6, 0, 109, 74, 86, true, {{198, 134}, {272, 200}}},
    };
    // Leaders in one side band never cross on these pictures in the "one-line" 342x270 tile.
    const std::vector<std::string> uncrossed = {
        "voron-v2",     "flashforge-adventurer-5m", "creality-k2-plus-cfs",
        "snapmaker-u1", "elegoo-centauri-carbon",   "qidi-q2"};

    std::vector<std::string> bad;
    int lined = 0, unlined = 0, crossing_checked = 0;
    for (const auto& [name, r] : all) {
        for (const auto& set : sets) {
            for (const auto& [w, h] : set.tiles) {
                const auto in = tile_input(set, r, w, h);
                const auto l = compute_callout_layout(in);
                const std::string at = name + " " + set.name + " " + std::to_string(w) + "x" +
                                       std::to_string(h) + " mode " + std::to_string(int(l.mode));
                const auto fail = [&](const char* what, CalloutKind k) {
                    bad.push_back(at + ": " + what + " " + std::to_string(int(k)));
                };
                if (!inside(l.image, w, h) || l.image.w <= 0)
                    bad.push_back(at + ": image");
                if (l.mode == CalloutMode::ImageOnly)
                    continue;
                const bool sides =
                    l.mode == CalloutMode::BothSides || l.mode == CalloutMode::OneSide;
                lined += sides;
                unlined += l.mode == CalloutMode::Pinned || l.mode == CalloutMode::Staggered;
                if (l.chips.size() + l.dropped.size() != in.active.size())
                    bad.push_back(at + ": a chip is neither placed nor dropped");
                for (const CalloutKind k : l.dropped)
                    if (std::none_of(in.active.begin(), in.active.end(),
                                     [&](const auto& c) { return c.kind == k && c.expendable; }))
                        fail("dropped", k);
                const bool crossing = sides && &set == &sets[0] && w == 342 &&
                                      std::count(uncrossed.begin(), uncrossed.end(), name) > 0;
                crossing_checked += crossing;
                for (size_t i = 0; i < l.chips.size(); ++i) {
                    const auto& c = l.chips[i];
                    const CalloutRect& box = c.rect;
                    if (!inside({box.x + in.edge_pad, box.y, box.w, box.h}, w + 2 * in.edge_pad, h))
                        fail("outside", c.kind);
                    // The point stands at least min_line clear of its own chip.
                    if (c.has_line && c.line_x0 + in.min_line > box.x &&
                        c.line_x0 - in.min_line < box.x + box.w &&
                        c.line_y0 + in.min_line > box.y && c.line_y0 - in.min_line < box.y + box.h)
                        fail("leader under", c.kind);
                    // Side chips are entered level, top and bottom chips vertically.
                    if (sides && c.has_line && c.line_ym != c.line_y1 && c.line_xm != c.line_x1)
                        fail("elbow", c.kind);
                    // A side chip covers only a right-hand column's share of the picture.
                    if (sides && overlaps(box, l.image) &&
                        (l.mode == CalloutMode::BothSides ||
                         (l.image.x + l.image.w - box.x) * 100 >
                             l.image.w * callout::detail::kMaxColumnOverlapPct))
                        fail("covers the picture", c.kind);
                    for (size_t j = i + 1; j < l.chips.size(); ++j) {
                        const auto& o = l.chips[j];
                        if (overlaps(box, o.rect))
                            fail("overlap", c.kind);
                        if (crossing && c.has_line && o.has_line &&
                            left_of_image(l, c) == left_of_image(l, o) && leaders_cross(c, o))
                            fail("crossing", c.kind);
                    }
                }
            }
        }
    }
    CHECK(bad == std::vector<std::string>{});
    CHECK(lined > 0);
    CHECK(unlined > 0);
    CHECK(crossing_checked > 0);
}

TEST_CASE("pinned: nozzle and fan merge into the toolhead chip",
          "[printer_image][callout_layout]") {
    auto in = base();
    in.active = {{CalloutKind::Nozzle, 70, NormPoint{0.51f, 0.28f}},
                 {CalloutKind::Fan, 40, NormPoint{0.49f, 0.21f}}};
    in.toolhead = CalloutChipIn{CalloutKind::Toolhead, 110, NormPoint{0.51f, 0.28f}};
    const auto l = compute_callout_layout(in);
    CHECK(l.toolhead_merged);
    CHECK(find(l, CalloutKind::Toolhead));
    CHECK_FALSE(find(l, CalloutKind::Nozzle));
    CHECK_FALSE(find(l, CalloutKind::Fan));
}

TEST_CASE("staggered chips stand compact at the area edges beside the full-size picture",
          "[printer_image][callout_layout]") {
    // Past the shrink limit for one column: no line mode fits, nothing shrinks.
    auto in = wide_past_limit();
    // The chamber's chip reaches past its point (x 60: the 186px picture at x 3).
    for (auto* v : {&in.budget, &in.active})
        for (auto& c : *v)
            c.w_compact = c.kind == CalloutKind::Chamber ? 85 : 40;
    const auto l = compute_callout_layout(in);
    REQUIRE(l.mode == CalloutMode::Staggered);
    CHECK(l.image.w == fit_image(in.area_w, in.area_h, in.image_w, in.image_h).w);
    REQUIRE(l.chips.size() == in.active.size());
    for (const auto& c : l.chips) {
        CHECK(c.rect.w == (c.kind == CalloutKind::Chamber ? 85 : 40));
        CHECK((c.rect.x == in.gap || c.rect.x + c.rect.w == in.area_w - in.gap));
        // A leader runs only from a point the chip's inner edge clears.
        if (c.has_line)
            CHECK((c.line_x0 >= c.rect.x + c.rect.w + in.min_line ||
                   c.line_x0 <= c.rect.x - in.min_line));
    }
    // Over its own point, the chamber chip needs no leader.
    const auto* chamber = find(l, CalloutKind::Chamber);
    REQUIRE(chamber);
    CHECK(chamber->rect.x == in.gap);
    CHECK_FALSE(chamber->has_line);
    const auto* bed = find(l, CalloutKind::Bed);
    REQUIRE(bed);
    CHECK(bed->has_line);

    // A left chip and a right chip level with each other: 85px leave a gap, 100px
    // meet over the picture and it pins. At 60px tall they fit no column.
    {
        auto pair = in;
        pair.budget = {{CalloutKind::Bed, 85, NormPoint{0.3f, 0.5f}},
                       {CalloutKind::Nozzle, 85, NormPoint{0.7f, 0.5f}}};
        for (auto& c : pair.budget) {
            c.w_compact = 85;
            c.h = c.h_compact = 60;
        }
        pair.active = pair.budget;
        CHECK(compute_callout_layout(pair).mode == CalloutMode::Staggered);
        for (auto* v : {&pair.budget, &pair.active})
            for (auto& c : *v)
                c.w_compact = 100;
        CHECK(compute_callout_layout(pair).mode == CalloutMode::Pinned);
    }

    // A chip wider than the area has no edge to stand against: it pins.
    for (auto* v : {&in.budget, &in.active})
        v->front().w_compact = in.area_w;
    CHECK(compute_callout_layout(in).mode == CalloutMode::Pinned);
}

TEST_CASE("mode comes from the budget, so the image does not move when chips change",
          "[printer_image][callout_layout]") {
    auto in = wide();
    in.area_w = 186 + 2 * (70 + in.gap + in.min_line) - 2;
    const auto full = compute_callout_layout(in);
    in.active = {{CalloutKind::Bed, 70, NormPoint{0.46f, 0.57f}}};
    const auto one = compute_callout_layout(in);
    CHECK(one.mode == full.mode);
    CHECK(one.image.x == full.image.x);
    in.active.clear();
    CHECK(compute_callout_layout(in).image.x == full.image.x);
}

TEST_CASE("toolhead group stacks contiguously in the nozzle band",
          "[printer_image][callout_layout]") {
    auto in = bands();
    in.budget = {{CalloutKind::Nozzle, 60, NormPoint{0.441f, 0.36f}},
                 {CalloutKind::Fan, 60, NormPoint{0.441f, 0.318f}},
                 {CalloutKind::HotendFan, 60, NormPoint{0.441f, 0.36f}},
                 {CalloutKind::Light, 60, NormPoint{0.811f, 0.14f}}};
    in.active = in.budget;
    const auto l = compute_callout_layout(in);
    REQUIRE((l.mode == CalloutMode::BothSides || l.mode == CalloutMode::OneSide));
    const auto *nozzle = find(l, CalloutKind::Nozzle), *fan = find(l, CalloutKind::Fan),
               *hot = find(l, CalloutKind::HotendFan);
    REQUIRE((nozzle && fan && hot));
    CHECK(left_of_image(l, *fan) == left_of_image(l, *nozzle));
    CHECK(left_of_image(l, *hot) == left_of_image(l, *nozzle));
    // One block: the normal gap between neighbours, nothing spread inside it.
    CHECK(hot->rect.y == fan->rect.y + in.chip_h + in.gap);
    CHECK(nozzle->rect.y == hot->rect.y + in.chip_h + in.gap);
}

TEST_CASE("hotend fan drops first when chips do not fit", "[printer_image][callout_layout]") {
    auto in = wide();
    in.area_w = 286; // one 70px column beside the image; a 170px chip overflows it
    // Dropping the hotend fan alone brings the widest chip down to 70px.
    in.budget = {{CalloutKind::Nozzle, 70, NormPoint{0.51f, 0.28f}},
                 {CalloutKind::Bed, 70, NormPoint{0.46f, 0.57f}},
                 {CalloutKind::Light, 50, NormPoint{0.8f, 0.2f}, true},
                 {CalloutKind::AuxFan, 50, std::nullopt, true},
                 {CalloutKind::HotendFan, 170, NormPoint{0.51f, 0.28f}, true}};
    in.active = in.budget;
    const auto l = compute_callout_layout(in);
    CHECK(l.mode != CalloutMode::Pinned);
    REQUIRE(l.dropped.size() == 1);
    CHECK(l.dropped[0] == CalloutKind::HotendFan);
    CHECK(find(l, CalloutKind::Light));
    CHECK(find(l, CalloutKind::AuxFan));

    // A pinned picture gives up every expected chip; the part fan's reading stays.
    auto tall = base();
    tall.area_w = 150;
    tall.area_h = 190;
    tall.chip_h = 30;
    tall.active = {{CalloutKind::Nozzle, 60, NormPoint{0.5f, 0.30f}},
                   {CalloutKind::Bed, 60, NormPoint{0.5f, 0.32f}},
                   {CalloutKind::Light, 40, NormPoint{0.5f, 0.34f}, true},
                   {CalloutKind::AuxFan, 40, NormPoint{0.5f, 0.36f}, true},
                   {CalloutKind::HotendFan, 40, NormPoint{0.5f, 0.38f}, true},
                   {CalloutKind::Fan, 40, NormPoint{0.5f, 0.40f}}};
    const auto p = compute_callout_layout(tall);
    REQUIRE(p.mode == CalloutMode::Pinned);
    CHECK(p.dropped.size() == 3);
    CHECK(find(p, CalloutKind::Light) == nullptr);
    CHECK(find(p, CalloutKind::AuxFan) == nullptr);
    CHECK(find(p, CalloutKind::HotendFan) == nullptr);
    CHECK(find(p, CalloutKind::Fan) != nullptr);
}

TEST_CASE("a taller tile never lays its callouts out worse than a shorter one",
          "[printer_image][callout_layout]") {
    for (const int w : {219, 318, 400})
        check_growth_never_worsens(true, w, 120, 700);
}

TEST_CASE("a wider tile never lays its callouts out worse than a narrower one",
          "[printer_image][callout_layout]") {
    for (const int h : {195, 351, 410, 600})
        check_growth_never_worsens(false, h, 120, 800);
}

TEST_CASE("pinned chip draws a leader only past leader_min_distance",
          "[printer_image][callout_layout]") {
    auto in = base();
    in.area_w = 240;
    in.area_h = 200;
    in.chip_h = 22;
    in.leader_min_distance = 12;
    in.active = {{CalloutKind::Nozzle, 60, NormPoint{0.5f, 0.5f}},
                 {CalloutKind::Bed, 60, NormPoint{0.5f, 0.5f}}};
    const auto l = compute_callout_layout(in);
    REQUIRE(l.mode == CalloutMode::Pinned);
    int lined = 0, plain = 0;
    for (const auto& c : l.chips) {
        if (c.has_line) {
            ++lined;
            const int cx = c.rect.x + c.rect.w / 2, cy = c.rect.y + c.rect.h / 2;
            CHECK(((cx - c.line_x0) * (cx - c.line_x0) + (cy - c.line_y0) * (cy - c.line_y0)) >
                  12 * 12);
            CHECK(c.line_x0 == l.image.x + l.image.w / 2);
        } else {
            ++plain;
        }
    }
    CHECK(lined == 1);
    CHECK(plain == 1);

    // The slid chip is 26px from its point: a larger threshold leaves it line-free.
    in.leader_min_distance = 40;
    for (const auto& c : compute_callout_layout(in).chips)
        CHECK_FALSE(c.has_line);
}

using helix::ui::CalloutPresenter;

namespace {

constexpr int kAreaW = 342;
constexpr int kAreaH = 270;

struct PresenterFixture : public LVGLUITestFixture {
    helix::Subject text_subj, shown_subj, compact_subj;
    char text_buf[16] = "210";
    lv_obj_t* area = nullptr;
    lv_obj_t* image = nullptr;

    PresenterFixture() {
        text_subj.init_string(text_buf, nullptr, sizeof(text_buf), "210");
        shown_subj.init_int(1);
        compact_subj.init_int(0);
        lv_xml_register_subject(nullptr, "cp_text", &text_subj);
        lv_xml_register_subject(nullptr, "cp_shown", &shown_subj);
        lv_xml_register_subject(nullptr, "cp_compact", &compact_subj);
        area = lv_obj_create(test_screen());
        lv_obj_set_size(area, kAreaW, kAreaH);
        lv_obj_set_style_pad_all(area, 0, 0);
        lv_obj_set_style_border_width(area, 0, 0);
        image = lv_image_create(area);
        lv_obj_update_layout(area);
    }

    lv_obj_t* make_chip() {
        const char* attrs[] = {"text_subject",    "cp_text",    "shown_subject", "cp_shown",
                               "compact_subject", "cp_compact", nullptr};
        return static_cast<lv_obj_t*>(lv_xml_create(area, "activity_chip", attrs));
    }

    CalloutPresenter::Chip chip(CalloutKind k, bool active, bool expendable = false) {
        CalloutPresenter::Chip c;
        c.kind = k;
        c.chip = make_chip();
        REQUIRE(c.chip != nullptr);
        c.in_budget = true;
        c.active = active;
        c.expendable = expendable;
        c.w_budget = c.w_full = c.w_compact = 60;
        return c;
    }

    CalloutPresenter::Config config() {
        CalloutPresenter::Config cfg;
        cfg.chip_h = cfg.compact_chip_h = 20;
        cfg.gap = 4;
        cfg.min_line = 8;
        return cfg;
    }
};

ImageRegions k1c_regions() {
    ImageRegions r;
    r.src_w = 1601;
    r.src_h = 1204;
    r.nozzle = {0.5f, 0.3f};
    r.bed_left = {0.3f, 0.8f};
    r.bed_right = {0.7f, 0.8f};
    return r;
}

} // namespace

TEST_CASE_METHOD(PresenterFixture, "CalloutPresenter place_image reports a change only once",
                 "[callout_presenter]") {
    CalloutPresenter presenter;
    const CalloutRect moved{10, 20, 100, 80};
    REQUIRE(presenter.place_image(image, &moved));
    REQUIRE_FALSE(presenter.place_image(image, &moved));
    REQUIRE(lv_obj_get_style_x(image, LV_PART_MAIN) == 10);
    REQUIRE(presenter.place_image(image, nullptr));
}

TEST_CASE_METHOD(PresenterFixture, "the chamber glow fills its windows, or a disc without them",
                 "[callout_presenter]") {
    CalloutPresenter::Parts parts;
    parts.area = area;
    parts.image = image;
    auto chamber = chip(CalloutKind::Chamber, true);
    chamber.glow = lv_image_create(area);
    chamber.glowing = true;
    parts.chips = {chamber};
    ImageRegions r = k1c_regions();
    r.chamber = NormPoint{0.5f, 0.5f};
    CalloutPresenter presenter;

    const auto drawn_w = [&] { return lv_obj_get_style_width(chamber.glow, LV_PART_MAIN); };
    const auto drawn_h = [&] { return lv_obj_get_style_height(chamber.glow, LV_PART_MAIN); };

    SECTION("no windows: a square disc on the chamber's point") {
        presenter.apply(parts, &r, 1601, 1204, config());
        REQUIRE(lv_image_get_src(chamber.glow) != nullptr);
        CHECK(drawn_w() == drawn_h());
        CHECK(drawn_w() > 0);
    }
    SECTION("windows: the mask spans them, and a moved window redraws it") {
        r.windows.push_back({{NormPoint{0.1f, 0.1f}, NormPoint{0.9f, 0.1f}, NormPoint{0.9f, 0.4f},
                              NormPoint{0.1f, 0.4f}}});
        presenter.apply(parts, &r, 1601, 1204, config());
        const void* const first = lv_image_get_src(chamber.glow);
        REQUIRE(first != nullptr);
        CHECK(drawn_w() > drawn_h());

        presenter.apply(parts, &r, 1601, 1204, config());
        CHECK(lv_image_get_src(chamber.glow) == first);

        r.windows[0][2].y = 0.6f;
        presenter.apply(parts, &r, 1601, 1204, config());
        const void* const second = lv_image_get_src(chamber.glow);
        CHECK(second != first);

        r.cutouts.push_back({{NormPoint{0.4f, 0.2f}, NormPoint{0.6f, 0.2f}, NormPoint{0.6f, 0.3f},
                              NormPoint{0.4f, 0.3f}}});
        presenter.apply(parts, &r, 1601, 1204, config());
        CHECK(lv_image_get_src(chamber.glow) != second);
    }
}

TEST_CASE_METHOD(PresenterFixture,
                 "a staggered chip over its own point empties its leader until the point is clear",
                 "[callout_presenter]") {
    CalloutPresenter::Parts parts;
    parts.area = area;
    parts.image = image;
    // Too tall for a band above or below the picture, and too wide for a
    // column beside it, in either form, so it staggers compact (130px).
    CalloutPresenter::Chip nozzle = chip(CalloutKind::Nozzle, true);
    nozzle.h = nozzle.h_compact = 250;
    nozzle.w_budget = nozzle.w_full = 260;
    nozzle.w_compact = nozzle.w_compact_budget = 130;
    nozzle.line = lv_line_create(area);
    const std::array<lv_point_precise_t, 3> stale = {{{1, 1}, {2, 2}, {3, 3}}};
    lv_line_set_points(nozzle.line, stale.data(), stale.size());
    parts.chips = {nozzle};
    ImageRegions r = k1c_regions();
    r.nozzle = {0.9f, 0.3f}; // under the right-edge chip
    CalloutPresenter presenter;
    REQUIRE(presenter.apply(parts, &r, 1601, 1204, config()).mode == CalloutMode::Staggered);
    CHECK(lv_line_get_point_count(nozzle.line) == 0);

    r.nozzle = {0.5f, 0.3f}; // well clear of it
    REQUIRE(presenter.apply(parts, &r, 1601, 1204, config()).mode == CalloutMode::Staggered);
    CHECK(lv_line_get_point_count(nozzle.line) == 3);
}

namespace {

// a picture taller than wide
constexpr int kCorexyW = 829, kCorexyH = 871;     // a squarer one
constexpr int kChipH = 22, kRowGap = 6, kGap = 4; // the print status tile's chips at micro

CalloutChipIn heater(CalloutKind k) {
    CalloutChipIn c{k, 100, NormPoint{0.5f, 0.5f}};
    c.w_row = 72;       // icon, reading, status glyph
    c.w_row_plain = 52; // icon and reading
    return c;
}

CalloutChipIn fan(CalloutKind k, bool expendable) {
    CalloutChipIn c{k, 80, NormPoint{0.6f, 0.4f}, expendable, 59};
    return c;
}

/// The print status printer tile in portrait, as measured at 272x480 (row 256)
/// and 320x480 (row 304), with the row offered and hidden.
CalloutLayoutInput portrait(int area_w, int area_h, int img_w, int img_h, int row_w) {
    CalloutLayoutInput in;
    in.area_w = area_w;
    in.area_h = area_h;
    in.image_w = img_w;
    in.image_h = img_h;
    in.tagged = true;
    in.chip_h = kChipH;
    in.compact_chip_h = 21;
    in.gap = kGap;
    in.min_line = 8;
    in.row = {row_w, kRowGap, false};
    in.budget = {heater(CalloutKind::Nozzle), heater(CalloutKind::Bed),
                 heater(CalloutKind::Chamber), fan(CalloutKind::Fan, false)};
    in.active = in.budget;
    return in;
}

void check_in_row(const CalloutLayout& l, int row_w) {
    CHECK(l.row_h == kChipH);
    for (size_t i = 0; i < l.chips.size(); ++i) {
        const CalloutRect& r = l.chips[i].rect;
        CHECK((r.x >= 0 && r.y >= 0 && r.x + r.w <= row_w && r.y + r.h <= l.row_h));
        CHECK_FALSE(l.chips[i].has_line);
        for (size_t j = i + 1; j < l.chips.size(); ++j)
            CHECK_FALSE(overlaps(r, l.chips[j].rect));
    }
}

} // namespace

TEST_CASE("row below: the row keeps the heaters' status glyphs where they fit",
          "[callout_layout][print_status]") {
    const auto l = compute_callout_layout(portrait(139, 202, kCorexyW, kCorexyH, 304));
    REQUIRE(l.mode == CalloutMode::RowBelow);
    CHECK_FALSE(l.row_plain);
    CHECK(l.chips.size() == 4);
    check_in_row(l, 304);
    // Heaters first, in reading order, the fan last.
    CHECK(l.chips.front().kind == CalloutKind::Nozzle);
    CHECK(l.chips.back().kind == CalloutKind::Fan);
}
