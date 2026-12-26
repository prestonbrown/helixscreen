// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What each backend's own signal becomes in the lane source model. Cases here
// assert on the POPULATED SOURCES; a SlotInfo read appears only where one is
// needed to establish a case's precondition.

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_slot_override.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ace_test_access.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/afc_lane_feed.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/happy_hare_test_access.h"
#include "test_helpers/qidi_box_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"
#include "test_helpers/toolchanger_test_access.h"
#include "toolchanger_addon.h"

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AceTestAccess;
using helix::Ad5xIfsTestAccess;
using helix::AfcTestAccess;
using helix::AmsBackendAce;
using helix::AmsBackendAd5xIfs;
using helix::AmsBackendAfc;
using helix::AmsBackendHappyHare;
using helix::AmsBackendQidi;
using helix::AmsBackendSnapmaker;
using helix::AmsBackendToolChanger;
using helix::HappyHareTestAccess;
using helix::QidiBoxTestAccess;
using helix::ToolChangerTestAccess;
using helix::ams::lane_sources;
using helix::printer::AmsBackendCfs;
using helix::test::RegisteredBackend;

namespace {
/// A backend with no Moonraker behind it, registered so its lane ids are real.
using Ad5xHarness = RegisteredBackend<AmsBackendAd5xIfs>;
using AfcHarness = RegisteredBackend<helix::test::SentAfc>;
using HappyHareHarness = RegisteredBackend<AmsBackendHappyHare>;
/// A CFS whose identity writes reach the box: an edit the box never receives
/// is refused, and these cases edit lanes.
class SentCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    helix::AmsError execute_gcode(const std::string& /*gcode*/) override {
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& /*gcode*/,
                                  helix::SharedCallback<void()> on_complete,
                                  helix::SharedCallback<void(const MoonrakerError&)> /*on_error*/,
                                  bool /*silent*/) override {
        if (on_complete) {
            on_complete();
        }
        return helix::AmsErrorHelper::success();
    }
};
using CfsHarness = helix::test::RegisteredWired<SentCfs>;
using AceHarness = RegisteredBackend<AmsBackendAce>;
using SnapmakerHarness = helix::test::RegisteredWired<AmsBackendSnapmaker>;
using ToolChangerHarness = RegisteredBackend<AmsBackendToolChanger>;
/// A QIDI Box whose SAVE_VARIABLEs reach the printer, as SentCfs.
class SentQidi : public AmsBackendQidi {
  public:
    using AmsBackendQidi::AmsBackendQidi;
    helix::AmsError execute_gcode(const std::string& /*gcode*/) override {
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& /*gcode*/,
                                  helix::SharedCallback<void()> on_complete,
                                  helix::SharedCallback<void(const MoonrakerError&)> /*on_error*/,
                                  bool /*silent*/) override {
        if (on_complete) {
            on_complete();
        }
        return helix::AmsErrorHelper::success();
    }
};
using QidiHarness = helix::test::RegisteredWired<SentQidi>;

/// An AFC backend running the real apply_user_edit dispatch chain, whose
/// SET_COLOR/SET_MATERIAL/SET_SPOOL_ID send answers the way a refused Moonraker call does:
/// through the error callback, after the send itself already returned
/// (prestonbrown/helixscreen#1633).
class RefusedGcodeAfc : public AmsBackendAfc {
  public:
    using AmsBackendAfc::AmsBackendAfc;

    // Per command: a case refusing only one SET_* proves that dispatch's own
    // cancel, where refusing both lets either cancel clear the shared guard.
    bool refuse_set_color = false;
    bool refuse_set_material = false;
    bool refuse_set_spool_id = false;

    helix::AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                                  helix::SharedCallback<void(const MoonrakerError&)> on_error,
                                  bool /*silent*/ = true) override {
        const bool refused = (refuse_set_color && gcode.rfind("SET_COLOR ", 0) == 0) ||
                             (refuse_set_material && gcode.rfind("SET_MATERIAL ", 0) == 0) ||
                             (refuse_set_spool_id && gcode.rfind("SET_SPOOL_ID ", 0) == 0);
        if (refused && on_error) {
            // Inline, on the dispatching thread, while apply_user_edit still
            // holds the backend mutex: the tightest shape the callback fires in.
            MoonrakerError err;
            err.type = MoonrakerErrorType::JSON_RPC_ERROR;
            err.message = "macro refused";
            on_error(err);
        }
        return helix::AmsErrorHelper::success();
    }
};

using RefusedGcodeAfcHarness = RegisteredBackend<RefusedGcodeAfc>;

/// One `box` object, delivered the way Moonraker delivers it. Which schema
/// parsed, and whether the frame counts as a full update at all, are decisions
/// the production entry point makes, so every CFS case drives that rather than
/// one of the two static parsers.
void feed_cfs_box(helix::test::WiredBackend<SentCfs>& backend, const nlohmann::json& box) {
    backend.fire_status({{"box", box}});
}

/// A community-fork `box` payload: a flat self-describing slots[] array.
nlohmann::json flat_box(nlohmann::json slots) {
    return nlohmann::json{{"api_version", 1}, {"slots", std::move(slots)}};
}

/// A stock Creality `box` payload carrying one unit's four bays. `filament` is
/// what marks the frame a full update on this schema.
nlohmann::json stock_box(const std::string& unit, nlohmann::json unit_json) {
    nlohmann::json box{{"filament", 0}};
    unit_json["state"] = "connect";
    box[unit] = std::move(unit_json);
    return box;
}

/// One hub status object, through the notify envelope the subscription path
/// unwraps. `slots` is a single Klipper status field, so Moonraker sends the
/// array whole: unlike AFC and Happy Hare there is no sub-field delta to model.
void feed_ace(AmsBackendAce& backend, const nlohmann::json& data) {
    nlohmann::json params;
    params["ace"] = data;
    nlohmann::json notification;
    notification["params"] = nlohmann::json::array({params, 0.0});
    AceTestAccess::handle_status_update(backend, notification);
}

/// One `[fila<N>]` section, the shape apply_filas_list() reads out of the
/// Box's officiall_filas_list.cfg.
std::string fila_section(int id, const std::string& name, const std::string& type) {
    return "[fila" + std::to_string(id) + "]\nfilament = " + name + "\ntype = " + type +
           "\nmin_temp = 230\nmax_temp = 250\n";
}

/// A filas list carrying one profile, one colour and one vendor row.
std::string filas_list(int fila_id, const std::string& type, int color_id,
                       const std::string& color_hex, int vendor_id, const std::string& vendor) {
    return fila_section(fila_id, type + " Basic", type) + "[colordict]\n" +
           std::to_string(color_id) + " = " + color_hex + "\n[vendor_list]\n" +
           std::to_string(vendor_id) + " = " + vendor + "\n";
}

/// Three fila profiles (two of them the same material under different names),
/// two palette rows and two vendor rows: enough table for a slot-0 edit, a
/// slot-1 control naming different rows, and a fila id change that decodes to
/// the same material.
std::string qidi_tables() {
    return fila_section(12, "PETG Basic", "PETG") + fila_section(14, "PETG Rapido", "PETG") +
           fila_section(40, "ABS Rapido", "ABS") +
           "[colordict]\n5 = #ED2C2C\n9 = #00FF00\n[vendor_list]\n3 = QIDI\n8 = Elegoo\n";
}

/// Capture the toasts a case fires, and stop capturing when it ends. The
/// insert rule's ask is a toast, so this is how a lane test observes it.
struct ToastRecorder {
    std::vector<std::string> messages;
    ToastRecorder() {
        helix::ui::set_test_toast_hook(
            [this](ToastSeverity, const std::string& msg, uint32_t) { messages.push_back(msg); });
    }
    ~ToastRecorder() {
        helix::ui::set_test_toast_hook(nullptr);
    }
};

/// Four lanes through AFC's own initialize_slots(), which is what a discovery
/// answer ends in.
void init_afc_lanes(AmsBackendAfc& backend) {
    AfcTestAccess::initialize_slots(backend,
                                    std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"});
}

/// One AFC lane_data payload, the Moonraker DB snapshot, keyed by lane name.
void feed_afc_lane_data(AmsBackendAfc& backend, const nlohmann::json& lane_data) {
    std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(backend));
    AfcTestAccess::apply_lane_data(backend, helix::afc::parse_lane_data(lane_data));
}

/// One AFC_stepper lane object, delivered the way Moonraker delivers it: a
/// notify_status_update carrying only the keys that changed. Every case here
/// drives the production path rather than the parse alone, because what makes
/// AFC different is that its frames are deltas.
void feed_afc_lane(AmsBackendAfc& backend, const std::string& lane_name,
                   const nlohmann::json& data) {
    nlohmann::json params;
    params["AFC_stepper " + lane_name] = data;
    nlohmann::json notification;
    notification["params"] = nlohmann::json::array({params, 0.0});
    AfcTestAccess::handle_status_update(backend, notification);
}

/// One printer.mmu object, delivered the way Moonraker delivers it: a
/// notify_status_update carrying only the keys that changed. Happy Hare's
/// frames are deltas, so every case here drives the production entry point
/// rather than the parse alone.
void feed_mmu(AmsBackendHappyHare& backend, const nlohmann::json& mmu) {
    nlohmann::json params;
    params["mmu"] = mmu;
    nlohmann::json notification;
    notification["params"] = nlohmann::json::array({params, 0.0});
    HappyHareTestAccess::handle_status_update(backend, notification);
}

/// One filament_detect object plus optional filament_feed channels, through
/// the wire. RFID identity arrives
/// under the filament_detect key; lane presence arrives from the feed's port
/// sensor and channel_state latch — the state array is the entrance/tag
/// reading and backs no presence claim.
void feed_filament_detect(helix::test::WiredBackend<AmsBackendSnapmaker>& backend,
                          const nlohmann::json& fd,
                          const nlohmann::json& feed = nlohmann::json::object()) {
    nlohmann::json status;
    status["filament_detect"] = fd;
    if (!feed.empty())
        status["filament_feed left"] = feed;
    backend.fire_status(status);
}

/// One print_task_config object, through the same wire. This is Snapmaker's
/// second identity writer and the one that files no observation, so a case
/// needs to drive it separately from filament_detect.
/// The backend's own print_stats reads standby: no print holds the heads.
void snapmaker_idle(helix::test::WiredBackend<AmsBackendSnapmaker>& backend) {
    backend.fire_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
}

/// One tool-changer status object, delivered the way Moonraker delivers it.
void feed_toolchanger(AmsBackendToolChanger& backend, const nlohmann::json& status) {
    nlohmann::json notification;
    notification["method"] = "notify_status_update";
    notification["params"] = nlohmann::json::array({status, 0.0});
    ToolChangerTestAccess::handle_status(backend, notification);
}

/// A stock upstream MedusaHC object list, which is what gives a tool changer
/// dock sensors at all. Without them every toolhead is assumed present and
/// EMPTY is not an answer the backend can reach.
helix::PrinterDiscovery medusahc_discovery() {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "tool T2",
                                            "pin_watch io", "servo my_servo", "extruder"}));
    return hw;
}
} // namespace

namespace {

struct PresenceStep {
    nlohmann::json frame;
    std::optional<bool> present;
};

/// Drives one lane through @p steps, reading the sensed record after each.
void expect_presence(helix::ams::LaneId lane, const std::vector<PresenceStep>& steps,
                     const std::function<void(const nlohmann::json&)>& feed) {
    for (const auto& step : steps) {
        CAPTURE(step.frame.dump());
        feed(step.frame);
        const auto sources = lane_sources(lane);
        CHECK((sources.sensed ? sources.sensed->present : std::optional<bool>{}) == step.present);
    }
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "presence is read, kept through silence, and retracted",
                 "[lane][ingest][ad5x][afc][happy_hare][ace][qidi]") {
    const std::optional<bool> unread;
    {
        INFO("AD5X: port presence means nothing until Ports is seen");
        Ad5xHarness h(nullptr, nullptr);
        expect_presence(h.lane(1), {{false, unread}, {true, false}}, [&](const nlohmann::json& s) {
            Ad5xIfsTestAccess::set_ifs_status_ports_seen(*h, s.get<bool>());
            Ad5xIfsTestAccess::set_port_presence(*h, 1, false);
        });
    }
    {
        INFO("AFC: a frame with no sensor key neither sets nor erases");
        AfcHarness h(nullptr, nullptr);
        init_afc_lanes(*h);
        expect_presence(h.lane(0),
                        {{{{"weight", 612.0}}, unread},
                         {{{"prep", true}, {"status", "Loaded"}}, true},
                         {{{"weight", 600.0}}, true}},
                        [&](const nlohmann::json& f) { feed_afc_lane(*h, "lane1", f); });
    }
    {
        INFO("Happy Hare: unknown is no reading, and withdraws one");
        HappyHareHarness h(nullptr, nullptr);
        expect_presence(h.lane(0), {{-1, unread}, {1, true}, {-1, unread}},
                        [&](const nlohmann::json& s) {
                            feed_mmu(*h, {{"gate_status", nlohmann::json::array({s, 1})}});
                        });
    }
    {
        INFO("ACE: no status key is silence, an unknown status retracts");
        AceHarness h(nullptr, nullptr);
        expect_presence(h.lane(0),
                        {{{{"type", "PLA"}}, unread},
                         {{{"status", "ready"}}, true},
                         {{{"type", "PLA"}}, true},
                         {{{"status", "unknown"}}, unread}},
                        [&](const nlohmann::json& slot) {
                            feed_ace(*h, {{"slots", nlohmann::json::array({slot})}});
                        });
    }
    {
        // A negative word is a jam, and a jam is filament in the path.
        INFO("Qidi: follows the state word, silence keeps it, an unknown word retracts");
        QidiHarness h;
        fire_vars(*h, {{"box_count", 1}});
        expect_presence(h.lane(0),
                        {{{{"slot0", 1}}, true},
                         {{{"enable_box", 1}}, true},
                         {{{"slot0", 99}}, unread},
                         {{{"slot0", 0}}, false},
                         {{{"slot0", 2}}, true},
                         {{{"slot0", -1}}, true}},
                        [&](const nlohmann::json& f) { fire_vars(*h, f); });
        CHECK(h->get_slot_info(0).status == helix::SlotStatus::BLOCKED);
    }
}

namespace {

enum class Wire { AD5X, AFC, HappyHare, CfsFlat, CfsStock, Ace };

/// A readable red on lane 0, then @p wire in the same field.
void expect_wire_color(Wire backend, const nlohmann::json& wire, std::optional<uint32_t> filed,
                       std::optional<uint32_t> shown) {
    auto check = [&](helix::AmsBackend& b, helix::ams::LaneId lane,
                     const std::function<void(const nlohmann::json&)>& feed,
                     const nlohmann::json& red) {
        feed(red);
        REQUIRE(lane_sources(lane).firmware.has_value());
        REQUIRE(lane_sources(lane).firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
        feed(wire);
        REQUIRE(lane_sources(lane).firmware.has_value());
        CHECK(lane_sources(lane).firmware->color_rgb == filed);
        if (shown) {
            CHECK(b.get_slot_info(0).color_rgb == *shown);
        }
    };
    switch (backend) {
    case Wire::AD5X: {
        Ad5xHarness h(nullptr, nullptr);
        Ad5xIfsTestAccess::set_ifs_status_ports_seen(*h, true);
        Ad5xIfsTestAccess::set_port_presence(*h, 0, true);
        check(
            *h, h.lane(0),
            [&](const nlohmann::json& c) {
                Ad5xIfsTestAccess::set_color(*h, 0, c.get<std::string>());
            },
            "ED2C2C");
        break;
    }
    case Wire::AFC: {
        AfcHarness h(nullptr, nullptr);
        init_afc_lanes(*h);
        check(
            *h, h.lane(0),
            [&](const nlohmann::json& c) {
                feed_afc_lane(*h, "lane1", {{"prep", true}, {"status", "Loaded"}, {"color", c}});
            },
            "#ED2C2C");
        break;
    }
    case Wire::HappyHare: {
        HappyHareHarness h(nullptr, nullptr);
        check(
            *h, h.lane(0),
            [&](const nlohmann::json& c) {
                feed_mmu(*h, {{"gate_status", {1}}, {"gate_color", nlohmann::json::array({c})}});
            },
            "ed2c2c");
        break;
    }
    case Wire::CfsFlat: {
        CfsHarness h;
        check(
            *h, h.lane(0),
            [&](const nlohmann::json& c) {
                feed_cfs_box(*h, flat_box(nlohmann::json::array({nlohmann::json{
                                     {"index", 0}, {"color", c}, {"present", true}}})));
            },
            "#ED2C2C");
        break;
    }
    case Wire::CfsStock: {
        CfsHarness h;
        check(
            *h, h.lane(0),
            [&](const nlohmann::json& c) {
                feed_cfs_box(*h, stock_box("T1", {{"vender", {"Creality"}},
                                                  {"remain_len", {"100"}},
                                                  {"color_value", nlohmann::json::array({c})},
                                                  {"material_type", {"-1"}}}));
            },
            "0ED2C2C");
        REQUIRE(lane_sources(h.lane(0)).sensed.has_value());
        CHECK(lane_sources(h.lane(0)).sensed->present == std::optional<bool>(true));
        break;
    }
    case Wire::Ace: {
        AceHarness h(nullptr, nullptr);
        check(
            *h, h.lane(0),
            [&](const nlohmann::json& c) {
                feed_ace(*h, {{"slots", nlohmann::json::array(
                                            {nlohmann::json{{"status", "ready"}, {"color", c}}})}});
            },
            "#ED2C2C");
        break;
    }
    }
}

struct WireColorRow {
    const char* name;
    Wire backend;
    nlohmann::json wire;
    std::optional<uint32_t> filed;
    std::optional<uint32_t> shown;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "each backend files its wire colour by the shared grammar",
                 "[lane][ingest][ad5x][afc][happy_hare][cfs][ace]") {
    constexpr uint32_t kRedRgb = 0xED2C2Cu;
    const std::optional<uint32_t> none;
    const std::optional<uint32_t> unchecked;
    const std::vector<WireColorRow> rows = {
        {"AD5X empty", Wire::AD5X, "", none, unchecked},
        {"AD5X black", Wire::AD5X, "000000", 0x000000u, unchecked},
        {"AD5X short form", Wire::AD5X, "ABC", 0xAABBCCu, unchecked},
        {"AD5X trailing junk", Wire::AD5X, "ED2C2Cjunk", none, unchecked},
        // AFC and Happy Hare tell unreadable (keep the last word) from empty (cleared).
        {"AFC unreadable", Wire::AFC, "#zzzzzz", kRedRgb, kRedRgb},
        {"AFC empty", Wire::AFC, "", none, helix::kAmsDefaultSlotColor},
        {"HH unreadable", Wire::HappyHare, "zzzzzz", kRedRgb, kRedRgb},
        {"HH empty", Wire::HappyHare, "", none, helix::kAmsDefaultSlotColor},
        {"CFS flat short form", Wire::CfsFlat, "#F00", 0xFF0000u, unchecked},
        {"CFS flat 0x", Wire::CfsFlat, "0xED2C2C", kRedRgb, unchecked},
        {"CFS flat alpha", Wire::CfsFlat, "112233FF", 0x112233u, unchecked},
        {"CFS flat junk", Wire::CfsFlat, "nothex", none, unchecked},
        {"CFS stock trailing junk", Wire::CfsStock, "0ED2C2CZZ", none, unchecked},
        {"CFS stock hashed", Wire::CfsStock, "#ED2C2C", kRedRgb, unchecked},
        {"CFS stock short form", Wire::CfsStock, "#F00", 0xFF0000u, unchecked},
        {"ACE short form", Wire::Ace, "#F00", 0xFF0000u, 0xFF0000u},
        {"ACE alpha", Wire::Ace, "112233FF", 0x112233u, unchecked},
        {"ACE trailing junk", Wire::Ace, "ED2C2CZZ", none, unchecked},
        // Black is a colour ACE reports, so unreadable must not land on it.
        {"ACE unreadable", Wire::Ace, "notahexvalue", none, kRedRgb},
        {"ACE short array", Wire::Ace, nlohmann::json::array({17}), none, unchecked},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        expect_wire_color(row.backend, row.wire, row.filed, row.shown);
    }
}

namespace {

/// Feeds a backend's frame, records a user's edit of another colour and material on @p slot, and
/// feeds the frame again. SlotInfo persists across frames with the edit re-laid on it, so a
/// translation reading it back would file the user's choice as the machine's own.
void edit_between_frames(helix::AmsBackend& backend, int slot, const std::function<void()>& frame) {
    frame();
    helix::SlotInfo edit = backend.get_slot_info(slot);
    edit.color_rgb = 0x00FF00u;
    edit.material = "ABS";
    helix::test::edit_slot_as_user(backend, slot, edit);
    frame();
    REQUIRE(backend.get_slot_info(slot).color_rgb == 0x00FF00u);
    REQUIRE(backend.get_slot_info(slot).material == "ABS");
}

void expect_machine_record(helix::ams::LaneId lane, const std::string& material) {
    const auto sources = lane_sources(lane);
    REQUIRE(sources.firmware.has_value());
    CHECK(sources.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(sources.firmware->material == material);
}

struct NamedRun {
    const char* name;
    void (*run)();
};

const NamedRun kEditRows[] = {
    {"AD5X IFS",
     [] {
         const auto path = std::filesystem::temp_directory_path() /
                           ("helix_lane_obs_ad5x_" + std::to_string(::getpid()) + ".json");
         Ad5xHarness harness(nullptr, nullptr);
         Ad5xIfsTestAccess::set_ifs_status_ports_seen(*harness, true);
         Ad5xIfsTestAccess::set_local_adventurer_json_path(*harness, path.string());
         edit_between_frames(*harness, 1, [&] {
             Ad5xIfsTestAccess::set_color(*harness, 1, "ED2C2C");
             Ad5xIfsTestAccess::set_material(*harness, 1, "PETG");
             Ad5xIfsTestAccess::set_port_presence(*harness, 1, true);
         });
         expect_machine_record(harness.lane(1), "PETG");

         // A lane the vendor file says nothing about, where our stored record alone has a colour.
         helix::ams::FilamentSlotOverride stored;
         stored.color_rgb = 0x00FF00u;
         stored.color_set = true;
         Ad5xIfsTestAccess::seed_override(*harness, 2, stored);
         Ad5xIfsTestAccess::set_port_presence(*harness, 2, true);
         REQUIRE(harness->get_slot_info(2).color_rgb == 0x00FF00u);
         REQUIRE(lane_sources(harness.lane(2)).firmware.has_value());
         CHECK_FALSE(lane_sources(harness.lane(2)).firmware->color_rgb.has_value());
         std::error_code ec;
         std::filesystem::remove(path, ec);
     }},
    {"AFC",
     [] {
         AfcHarness harness(nullptr, nullptr);
         init_afc_lanes(*harness);
         edit_between_frames(*harness, 1, [&] {
             feed_afc_lane(*harness, "lane2",
                           {{"prep", true},
                            {"status", "Loaded"},
                            {"color", "#ED2C2C"},
                            {"material", "PETG"}});
         });
         expect_machine_record(harness.lane(1), "PETG");
     }},
    {"Happy Hare",
     [] {
         HappyHareHarness harness(nullptr, nullptr);
         edit_between_frames(*harness, 1, [&] {
             // gate_spool_id is what makes the lane re-layer run on this path.
             feed_mmu(*harness, {{"gate_status", nlohmann::json::array({1, 1})},
                                 {"gate_color", nlohmann::json::array({"a4b2bc", "ed2c2c"})},
                                 {"gate_material", nlohmann::json::array({"PLA", "PETG"})},
                                 {"gate_spool_id", nlohmann::json::array({0, 0})}});
         });
         expect_machine_record(harness.lane(1), "PETG");
     }},
    {"CFS",
     [] {
         CfsHarness harness;
         edit_between_frames(*harness, 1, [&] {
             feed_cfs_box(*harness, flat_box(nlohmann::json::array(
                                        {nlohmann::json{{"index", 0}, {"present", false}},
                                         nlohmann::json{{"index", 1},
                                                        {"material", "PETG"},
                                                        {"color", "#ED2C2C"},
                                                        {"present", true}}})));
         });
         expect_machine_record(harness.lane(1), "PETG");
     }},
    {"ACE",
     [] {
         AceHarness harness(nullptr, nullptr);
         edit_between_frames(*harness, 1, [&] {
             feed_ace(*harness,
                      {{"slots", nlohmann::json::array({nlohmann::json{{"status", "empty"}},
                                                        nlohmann::json{{"status", "ready"},
                                                                       {"color", {237, 44, 44}},
                                                                       {"type", "PETG"}}})}});
         });
         expect_machine_record(harness.lane(1), "PETG");

         // A frame stating occupancy alone: the slot holds the user's colour and material under
         // keys this frame never mentions.
         feed_ace(*harness,
                  {{"slots", nlohmann::json::array({nlohmann::json{{"status", "empty"}},
                                                    nlohmann::json{{"status", "ready"}}})}});
         REQUIRE(harness->get_slot_info(1).color_rgb == 0x00FF00u);
         REQUIRE(lane_sources(harness.lane(1)).firmware.has_value());
         CHECK_FALSE(lane_sources(harness.lane(1)).firmware->color_rgb.has_value());
         CHECK_FALSE(lane_sources(harness.lane(1)).firmware->material.has_value());
     }},
    {"Snapmaker",
     [] {
         SnapmakerHarness harness;
         snapmaker_idle(*harness); // an edit writes print_task_config only once a state is read
         edit_between_frames(*harness, 0, [&] {
             feed_filament_detect(
                 *harness, {{"state", {1}},
                            {"info", nlohmann::json::array({nlohmann::json{
                                         {"MAIN_TYPE", "PLA"}, {"ARGB_COLOR", 0xFFED2C2C}}})}});
         });
         expect_machine_record(harness.lane(0), "PLA");
     }},
    {"ToolChanger",
     [] {
         // A person's edit is this backend's only identity, so it files no vendor record at all.
         ToolChangerHarness harness(nullptr, nullptr);
         harness->set_discovered_tools({"T0", "T1"});
         helix::ams::reset_lane_sources();
         edit_between_frames(*harness, 0, [&] {
             feed_toolchanger(*harness,
                              {{"toolchanger", {{"status", "ready"}, {"tool_number", 0}}}});
         });
         const auto lane = lane_sources(harness.lane(0));
         REQUIRE(lane.sensed.has_value());
         CHECK(lane.sensed->tool_docked == std::optional<bool>(true));
         CHECK_FALSE(lane.firmware.has_value());
     }},
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "an override never reaches a backend's vendor-cache record",
                 "[lane][ingest][ad5x][afc][happy_hare][cfs][ace][snapmaker][toolchanger]") {
    for (const auto& row : kEditRows) {
        INFO(row.name);
        row.run();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC splits its sensors, its own store and its weight",
                 "[lane][ingest][afc]") {
    AfcHarness harness(nullptr, nullptr);
    init_afc_lanes(*harness);

    // Sensors alone: nothing has been weighed.
    feed_afc_lane(*harness, "lane1", {{"prep", true}, {"status", "Loaded"}});
    auto lane = lane_sources(harness.lane(0));
    REQUIRE(lane.metered.has_value());
    CHECK_FALSE(lane.metered->remaining_weight_g.has_value());
    CHECK_FALSE(lane.metered->total_weight_g.has_value());

    feed_afc_lane(*harness, "lane1",
                  {{"load", true},
                   {"color", "#ED2C2C"},
                   {"material", "PETG"},
                   {"filament_name", "Galaxy Black"},
                   {"spool_vendor", "Kingroon"},
                   {"weight", 612.0},
                   {"spool_id", 7},
                   {"initial_weight", 1000.0}});
    lane = lane_sources(harness.lane(0));
    REQUIRE(lane.sensed.has_value());
    CHECK(lane.sensed->present == std::optional<bool>(true));
    CHECK_FALSE(lane.sensed->color_rgb.has_value());
    CHECK_FALSE(lane.sensed->material.has_value());
    REQUIRE(lane.firmware.has_value());
    CHECK(lane.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(lane.firmware->material == "PETG");
    CHECK(lane.firmware->spool_name == "Galaxy Black");
    CHECK(lane.firmware->brand == "Kingroon");
    CHECK(lane.firmware->spoolman_id == 7);
    CHECK_FALSE(lane.firmware->present.has_value());
    REQUIRE(lane.metered.has_value());
    CHECK(lane.metered->remaining_weight_g == std::optional<float>(612.0F));
    CHECK(lane.metered->total_weight_g == std::optional<float>(1000.0F));
    CHECK_FALSE(lane.metered->material.has_value());
    CHECK_FALSE(lane.metered->present.has_value());

    // An eject empties AFC's own store: an empty value is a clear.
    feed_afc_lane(*harness, "lane1",
                  {{"prep", false},
                   {"load", false},
                   {"status", "None"},
                   {"color", ""},
                   {"material", ""},
                   {"filament_name", ""}});
    lane = lane_sources(harness.lane(0));
    REQUIRE(lane.sensed.has_value());
    CHECK(lane.sensed->present == std::optional<bool>(false));
    REQUIRE(lane.firmware.has_value());
    CHECK_FALSE(lane.firmware->color_rgb.has_value());
    CHECK_FALSE(lane.firmware->material.has_value());
    CHECK_FALSE(lane.firmware->spool_name.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Clear Spool on a previously edited lane shows nothing afterwards",
                 "[lane][ingest][afc]") {
    AfcHarness harness(nullptr, nullptr);
    init_afc_lanes(*harness);

    feed_afc_lane(
        *harness, "lane1",
        {{"prep", true}, {"status", "Loaded"}, {"color", "#ED2C2C"}, {"material", "PLA"}});

    auto edit = harness->get_slot_info(0);
    edit.color_rgb = 0x00FF00u;
    edit.material = "PETG";
    helix::test::edit_slot_as_user(*harness, 0, edit);

    feed_afc_lane(*harness, "lane1", {{"color", "#00FF00"}, {"material", "PETG"}});

    // Clear Spool empties the lane in firmware field by field, so the next
    // status frame publishes the emptied keys with WEIGHT=0. Nothing of the
    // edit's identity may survive that frame on screen.
    harness->clear_slot_override(0);
    feed_afc_lane(*harness, "lane1",
                  {{"status", "Loaded"}, {"color", ""}, {"material", ""}, {"weight", 0.0}});

    const auto info = harness->get_slot_info(0);
    CHECK(info.material.empty());
    CHECK(info.color_rgb == helix::kAmsDefaultSlotColor);
    CHECK(info.remaining_weight_g == -1.0F);
    CHECK(info.total_weight_g == -1.0F);
    CHECK(info.brand.empty());

    const auto after = lane_sources(harness.lane(0));
    REQUIRE(after.firmware.has_value());
    CHECK_FALSE(after.firmware->color_rgb.has_value());
    CHECK_FALSE(after.firmware->material.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "a SET_* Moonraker refuses withdraws the edit's pending record",
                 "[lane][pending][afc]") {
    RefusedGcodeAfcHarness harness(nullptr, nullptr);
    SECTION("a refused SET_COLOR") {
        harness->refuse_set_color = true;
    }
    SECTION("a refused SET_MATERIAL") {
        harness->refuse_set_material = true;
    }
    SECTION("a refused SET_SPOOL_ID") {
        harness->refuse_set_spool_id = true;
    }
    init_afc_lanes(*harness);
    feed_afc_lane(
        *harness, "lane1",
        {{"prep", true}, {"status", "Loaded"}, {"color", "#ED2C2C"}, {"material", "PLA"}});

    auto edit = harness->get_slot_info(0);
    edit.color_rgb = 0x00FF00u;
    edit.material = "PETG";
    edit.spoolman_id = harness->refuse_set_spool_id ? 42 : 0;
    helix::test::edit_slot_as_user(*harness, 0, edit);
    REQUIRE(lane_sources(harness.lane(0)).pending.has_value());
    const auto has_record = [&] {
        std::lock_guard<std::mutex> lock(helix::AfcTestAccess::mutex(*harness));
        return helix::AfcTestAccess::overrides(*harness).count(0) > 0;
    };
    REQUIRE(has_record());

    // The refusal arrives on the error callback and hops to the main thread.
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lane_sources(harness.lane(0)).pending.has_value());
    CHECK(harness->get_slot_info(0).material == "PLA");
    CHECK(harness->get_slot_info(0).spoolman_id == 0);
    // A saved record would bring the refused edit back on the next start.
    CHECK_FALSE(has_record());
}

namespace {

/// What one lane's frame states. A null colour is a lane holding no spool.
struct Spool {
    const char* hex;
    uint32_t rgb;
    const char* material;
};

constexpr Spool kNoSpool{nullptr, 0, ""};
constexpr Spool kRed{"ed2c2c", 0xED2C2Cu, "PETG"};
constexpr Spool kBlue{"00aeff", 0x00AEFFu, "PLA"};

void expect_spool(helix::ams::LaneId lane, const Spool& spool) {
    const auto sources = lane_sources(lane);
    REQUIRE(sources.firmware.has_value());
    if (spool.hex == nullptr) {
        CHECK_FALSE(sources.firmware->color_rgb.has_value());
        CHECK_FALSE(sources.firmware->material.has_value());
    } else {
        CHECK(sources.firmware->color_rgb == std::optional<uint32_t>(spool.rgb));
        CHECK(sources.firmware->material == spool.material);
    }
}

/// Lane 0 gets a spool while lane 1 states none, then lane 1 gets its own.
void expect_lanes_stay_apart(const std::function<void(const Spool&, const Spool&)>& feed,
                             helix::ams::LaneId first, helix::ams::LaneId second) {
    feed(kRed, kNoSpool);
    expect_spool(first, kRed);
    expect_spool(second, kNoSpool);
    feed(kRed, kBlue);
    expect_spool(first, kRed);
    expect_spool(second, kBlue);
}

const NamedRun kLaneRows[] = {
    {"AFC",
     [] {
         AfcHarness harness(nullptr, nullptr);
         init_afc_lanes(*harness);
         auto lane = [&](const char* name, const Spool& s) {
             nlohmann::json data{{"prep", s.hex != nullptr}, {"status", s.hex ? "Loaded" : "None"}};
             if (s.hex) {
                 data["color"] = std::string("#") + s.hex;
                 data["material"] = s.material;
             }
             feed_afc_lane(*harness, name, data);
         };
         expect_lanes_stay_apart(
             [&](const Spool& a, const Spool& b) {
                 lane("lane1", a);
                 lane("lane2", b);
             },
             harness.lane(0), harness.lane(1));
     }},
    {"Happy Hare",
     [] {
         HappyHareHarness harness(nullptr, nullptr);
         expect_lanes_stay_apart(
             [&](const Spool& a, const Spool& b) {
                 feed_mmu(*harness, {{"gate_status", {a.hex ? 1 : 0, b.hex ? 1 : 0}},
                                     {"gate_color", {a.hex ? a.hex : "", b.hex ? b.hex : ""}},
                                     {"gate_material", {a.material, b.material}}});
             },
             harness.lane(0), harness.lane(1));
     }},
    {"CFS",
     [] {
         CfsHarness harness;
         auto bay = [](int index, const Spool& s) {
             return nlohmann::json{{"index", index},
                                   {"material", s.hex ? s.material : "None"},
                                   {"color", s.hex ? s.hex : "None"},
                                   {"present", s.hex != nullptr}};
         };
         expect_lanes_stay_apart(
             [&](const Spool& a, const Spool& b) {
                 feed_cfs_box(*harness, flat_box(nlohmann::json::array({bay(0, a), bay(1, b)})));
             },
             harness.lane(0), harness.lane(1));
     }},
    {"ACE",
     [] {
         AceHarness harness(nullptr, nullptr);
         auto slot = [](const Spool& s) {
             if (!s.hex)
                 return nlohmann::json{{"status", "empty"}};
             return nlohmann::json{{"status", "ready"}, {"color", s.hex}, {"type", s.material}};
         };
         expect_lanes_stay_apart(
             [&](const Spool& a, const Spool& b) {
                 feed_ace(*harness, {{"slots", nlohmann::json::array({slot(a), slot(b)})}});
             },
             harness.lane(0), harness.lane(1));
     }},
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "each lane accumulates its own identity",
                 "[lane][ingest][afc][happy_hare][cfs][ace]") {
    for (const auto& row : kLaneRows) {
        INFO(row.name);
        row.run();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a spool id AFC did not state is not filed as one",
                 "[lane][ingest][afc]") {
    AfcHarness harness(nullptr, nullptr);
    init_afc_lanes(*harness);

    // The user binds a spool to the lane.
    helix::SlotInfo edit = harness->get_slot_info(0);
    edit.spoolman_id = 99;
    helix::test::edit_slot_as_user(*harness, 0, edit);

    // AFC unlinks the lane; the user's own binding still stands on the merged
    // slot, which is the precondition rather than the behaviour.
    feed_afc_lane(*harness, "lane1", {{"prep", true}, {"status", "Loaded"}, {"spool_id", nullptr}});
    REQUIRE(harness->get_slot_info(0).spoolman_id == 99);
    REQUIRE_FALSE(lane_sources(harness.lane(0)).firmware->spoolman_id.has_value());

    // A spool_id that is neither an integer nor null states nothing. Reading
    // the merged slot here would file the user's 99 as AFC's own word.
    feed_afc_lane(*harness, "lane1", {{"spool_id", "junk"}});

    const auto lane = lane_sources(harness.lane(0));
    REQUIRE(lane.firmware.has_value());
    CHECK_FALSE(lane.firmware->spoolman_id.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC's DB snapshot and status frames build one record",
                 "[lane][ingest][afc]") {
    AfcHarness harness(nullptr, nullptr);
    init_afc_lanes(*harness);

    // The snapshot alone files identity, and neither senses nor weighs.
    feed_afc_lane_data(*harness, {{"lane3",
                                   {{"color", "#ED2C2C"},
                                    {"material", "PETG"},
                                    {"name", "Galaxy Black"},
                                    {"vendor_name", "Kingroon"},
                                    {"spool_id", 7}}}});
    auto lane = lane_sources(harness.lane(2));
    REQUIRE(lane.firmware.has_value());
    CHECK(lane.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(lane.firmware->material == "PETG");
    CHECK(lane.firmware->spool_name == "Galaxy Black");
    CHECK(lane.firmware->brand == "Kingroon");
    CHECK(lane.firmware->spoolman_id == 7);
    CHECK_FALSE(lane.sensed.has_value());
    CHECK_FALSE(lane.metered.has_value());

    // Unreadable keeps the last colour; only empty removes it.
    feed_afc_lane_data(*harness, {{"lane3", {{"color", "#zzzzzz"}}}});
    CHECK(lane_sources(harness.lane(2)).firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    feed_afc_lane_data(*harness, {{"lane3", {{"color", ""}}}});
    CHECK_FALSE(lane_sources(harness.lane(2)).firmware->color_rgb.has_value());

    // The two parsers accumulate: the filament name reaches older AFC only through the snapshot.
    feed_afc_lane(*harness, "lane1",
                  {{"prep", true},
                   {"status", "Loaded"},
                   {"color", "#ED2C2C"},
                   {"material", "PETG"},
                   {"weight", 612.0}});
    feed_afc_lane_data(*harness, {{"lane1", {{"name", "Galaxy Black"}}}});
    lane = lane_sources(harness.lane(0));
    REQUIRE(lane.firmware.has_value());
    CHECK(lane.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(lane.firmware->material == "PETG");
    CHECK(lane.firmware->spool_name == "Galaxy Black");
    REQUIRE(lane.sensed.has_value());
    CHECK(lane.sensed->present == std::optional<bool>(true));
    REQUIRE(lane.metered.has_value());
    CHECK(lane.metered->remaining_weight_g == std::optional<float>(612.0F));

    feed_afc_lane_data(*harness, {{"lane1", {{"name", ""}}}});
    lane = lane_sources(harness.lane(0));
    CHECK_FALSE(lane.firmware->spool_name.has_value());
    CHECK(lane.firmware->material == "PETG");
}

TEST_CASE_METHOD(LVGLTestFixture, "Happy Hare splits gate status from gate metadata",
                 "[lane][ingest][happy_hare]") {
    HappyHareHarness harness(nullptr, nullptr);

    // gate_color_rgb wins over the hex strings, as packed integers or float triplets. An empty
    // gate still remembers what it last held, black included.
    feed_mmu(*harness,
             {{"gate_status", {1, 0, 1}},
              {"gate_color_rgb", nlohmann::json::array({0xED2C2C, 0x000000, {0.0, 1.0, 0.0}})},
              {"gate_color", {"a4b2bc", "a4b2bc", "a4b2bc"}},
              {"gate_material", {"PETG", "PLA", ""}},
              {"gate_spool_id", {7, 0, 0}}});

    const auto gate0 = lane_sources(harness.lane(0));
    REQUIRE(gate0.sensed.has_value());
    CHECK(gate0.sensed->present == std::optional<bool>(true));
    CHECK_FALSE(gate0.sensed->color_rgb.has_value());
    CHECK_FALSE(gate0.sensed->material.has_value());
    REQUIRE(gate0.firmware.has_value());
    CHECK(gate0.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(gate0.firmware->material == "PETG");
    CHECK(gate0.firmware->spoolman_id == 7);
    CHECK_FALSE(gate0.firmware->present.has_value());
    CHECK_FALSE(gate0.metered.has_value());

    const auto gate1 = lane_sources(harness.lane(1));
    REQUIRE(gate1.sensed.has_value());
    CHECK(gate1.sensed->present == std::optional<bool>(false));
    REQUIRE(gate1.firmware.has_value());
    CHECK(gate1.firmware->color_rgb == std::optional<uint32_t>(0x000000u));
    // Spool id 0 is a clear, not a spool numbered zero.
    CHECK_FALSE(gate1.firmware->spoolman_id.has_value());

    const auto gate2 = lane_sources(harness.lane(2));
    REQUIRE(gate2.firmware.has_value());
    CHECK(gate2.firmware->color_rgb == std::optional<uint32_t>(0x00FF00u));
    CHECK_FALSE(gate2.firmware->material.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "Happy Hare files no reading for a gate it has no slot for",
                 "[lane][ingest][happy_hare]") {
    HappyHareHarness harness(nullptr, nullptr);

    // The gate count is fixed by the first gate_status frame, so a longer array
    // later names gates the backend never built a slot for.
    feed_mmu(*harness, {{"gate_status", nlohmann::json::array({1, 1})}});
    feed_mmu(*harness, {{"gate_status", nlohmann::json::array({1, 1, 1, 1})}});

    // Precondition, not the behaviour: without this the assertions below would
    // hold on a backend that had quietly grown the slots after all.
    REQUIRE(harness->get_slot_info(2).slot_index == -1);

    // Proof the path ran on the same frame: the gates that do exist reported.
    const auto real_gate = lane_sources(harness.lane(1));
    REQUIRE(real_gate.sensed.has_value());
    REQUIRE(real_gate.sensed->present.has_value());
    CHECK(*real_gate.sensed->present == true);

    CHECK_FALSE(lane_sources(harness.lane(2)).sensed.has_value());
    CHECK_FALSE(lane_sources(harness.lane(3)).sensed.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "Happy Hare's gate name is the spool's, and gate_name wins",
                 "[lane][ingest][happy_hare]") {
    HappyHareHarness harness(nullptr, nullptr);

    feed_mmu(*harness, {{"gate_status", nlohmann::json::array({1, 1})},
                        {"gate_name", nlohmann::json::array({"Galaxy Black", ""})},
                        {"gate_filament_name", nlohmann::json::array({"EMU Black", "EMU Blue"})}});

    // gate_name is the MMU's own field; gate_filament_name only fills a gap.
    const auto named = lane_sources(harness.lane(0));
    REQUIRE(named.firmware.has_value());
    CHECK(named.firmware->spool_name == "Galaxy Black");
    CHECK_FALSE(named.firmware->color_name.has_value());

    const auto filled = lane_sources(harness.lane(1));
    REQUIRE(filled.firmware.has_value());
    CHECK(filled.firmware->spool_name == "EMU Blue");

    // A gate whose gate_name is wiped takes the gate_filament_name the MMU
    // still states for it.
    feed_mmu(*harness, {{"gate_name", nlohmann::json::array({"", ""})}});
    const auto wiped = lane_sources(harness.lane(0));
    REQUIRE(wiped.firmware.has_value());
    CHECK(wiped.firmware->spool_name == "EMU Black");

    // Once both keys are empty the gate carries no name.
    feed_mmu(*harness, {{"gate_filament_name", nlohmann::json::array({"", "EMU Blue"})}});
    const auto cleared = lane_sources(harness.lane(0));
    REQUIRE(cleared.firmware.has_value());
    CHECK_FALSE(cleared.firmware->spool_name.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "clearing one field of a gate does not bring the old value back",
                 "[lane][ingest][happy_hare]") {
    HappyHareHarness harness(nullptr, nullptr);

    feed_mmu(*harness, {{"gate_status", nlohmann::json::array({1})},
                        {"gate_color", nlohmann::json::array({"ed2c2c"})},
                        {"gate_material", nlohmann::json::array({"PLA"})}});

    // The user clears the material and keeps the colour. Happy Hare keeps an
    // omitted parameter at its current value, so the write must carry the
    // explicit empty or the gate map goes on remembering PLA - and once the
    // override is gone that remembered value would stand as the machine's
    // own word on what the user deliberately removed.
    auto edit = harness->get_slot_info(0);
    edit.material = "";
    helix::test::edit_slot_as_user(*harness, 0, edit);

    feed_mmu(*harness, {{"gate_material", nlohmann::json::array({""})}});

    const auto cleared = lane_sources(harness.lane(0));
    REQUIRE(cleared.firmware.has_value());
    CHECK_FALSE(cleared.firmware->material.has_value());
    REQUIRE(cleared.firmware->color_rgb.has_value());
    CHECK(*cleared.firmware->color_rgb == 0xED2C2Cu);

    harness->clear_slot_override(0);
    const auto resolved = helix::ams::resolved_lane(harness.lane(0));
    CHECK_FALSE(resolved.material.has_value());
    // The colour the edit kept survives the clear as the gate map's reading.
    REQUIRE(resolved.color_rgb.has_value());
    CHECK(*resolved.color_rgb == 0xED2C2Cu);
}

namespace {

/// A user's edit of the details standing on slot 0.
void edit_details(helix::AmsBackend& backend) {
    helix::SlotInfo edit = backend.get_slot_info(0);
    edit.material = "PETG Basic";
    edit.color_rgb = 0xED2C2Cu;
    edit.brand = "QIDI";
    helix::test::edit_slot_as_user(backend, 0, edit);
}

/// One insert: the frame the edit is made over, then the frame that follows it.
struct InsertRow {
    const char* name;
    bool happy_hare;
    nlohmann::json before;
    nlohmann::json after;
    size_t asks;
    const char* material; ///< nullptr: the bound spool names the material, unchecked here
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "an insert asks only when nothing says it is the same spool",
                 "[lane][ingest][happy_hare][qidi][1710]") {
    const nlohmann::json qidi_empty{{"box_count", 1},
                                    {"slot0", 0},
                                    {"filament_slot0", 12},
                                    {"color_slot0", 5},
                                    {"vendor_slot0", 3}};
    const std::vector<InsertRow> rows = {
        // Happy Hare senses occupancy alone and nothing names a spool: keep the details, ask.
        {"HH nothing names a spool",
         true,
         {{"gate_status", {0}}, {"gate_color", {"ed2c2c"}}, {"gate_material", {"PLA"}}},
         {{"gate_status", {1}}},
         1,
         "PETG Basic"},
        {"HH the MMU names the spool",
         true,
         {{"gate_status", {0}}, {"gate_spool_id", {7}}},
         {{"gate_status", {1}}, {"gate_spool_id", {7}}},
         0,
         nullptr},
        {"HH no insert",
         true,
         {{"gate_status", {1}}, {"gate_color", {"ed2c2c"}}},
         {{"gate_status", {1}}},
         0,
         "PETG Basic"},
        // Both fila rows are PETG under another name, so this is one spool.
        {"Qidi rows that decode alike",
         false,
         {{"box_count", 1}, {"filament_slot0", 12}, {"color_slot0", 5}, {"vendor_slot0", 3}},
         {{"box_count", 1}, {"filament_slot0", 14}, {"color_slot0", 5}, {"vendor_slot0", 3}},
         0,
         "PETG"},
        // The saved ids are the Box's memory of the last spool, not a read of this one.
        {"Qidi reader read nothing",
         false,
         qidi_empty,
         {{"box_count", 1}, {"slot0", 1}},
         1,
         "PETG"},
        {"Qidi tag decodes the same",
         false,
         qidi_empty,
         {{"box_count", 1},
          {"slot0", 1},
          {"filament_slot0", 14},
          {"color_slot0", 5},
          {"vendor_slot0", 3}},
         0,
         "PETG"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ToastRecorder toasts;
        auto drive = [&](helix::AmsBackend& backend, helix::ams::LaneId lane, const auto& feed) {
            feed(row.before);
            edit_details(backend);
            feed(row.after);
            helix::ui::UpdateQueue::instance().drain();
            CHECK(toasts.messages.size() == row.asks);
            // Asking changes nothing: the declared details stand until answered.
            if (!row.material) {
                return;
            }
            if (row.happy_hare) {
                CHECK(helix::ams::resolved_lane(lane).material == std::string(row.material));
            } else {
                CHECK(backend.get_slot_info(0).material == row.material);
            }
        };
        if (row.happy_hare) {
            HappyHareHarness h(nullptr, nullptr);
            drive(*h, h.lane(0), [&](const nlohmann::json& f) { feed_mmu(*h, f); });
            // Happy Hare counts its gates from 0.
            if (row.asks == 1) {
                REQUIRE(toasts.messages.size() == 1);
                CHECK(toasts.messages.front().find("Gate 0") != std::string::npos);
            }
        } else {
            QidiHarness h;
            QidiBoxTestAccess::apply_filas_list(*h, qidi_tables());
            drive(*h, h.lane(0), [&](const nlohmann::json& f) { fire_vars(*h, f); });
        }
    }
}

// --- CFS ---------------------------------------------------------------

TEST_CASE_METHOD(LVGLTestFixture, "CFS splits bay occupancy from the box's tag memory",
                 "[lane][ingest][cfs]") {
    CfsHarness harness;

    feed_cfs_box(*harness,
                 flat_box(nlohmann::json::array({nlohmann::json{{"index", 0},
                                                                {"material", "PLA"},
                                                                {"brand", "Creality"},
                                                                {"name", "Hyper PLA"},
                                                                {"color", "#ED2C2C"},
                                                                {"present", true},
                                                                {"loaded", false},
                                                                {"spoolman_id", 7}},
                                                 nlohmann::json{{"index", 1},
                                                                {"material", "None"},
                                                                {"brand", "None"},
                                                                {"name", "None"},
                                                                {"color", "None"},
                                                                {"present", false},
                                                                {"loaded", false},
                                                                {"spoolman_id", nullptr}}})));

    const auto loaded_bay = lane_sources(harness.lane(0));
    REQUIRE(loaded_bay.sensed.has_value());
    REQUIRE(loaded_bay.sensed->present.has_value());
    CHECK(*loaded_bay.sensed->present == true);
    // Occupancy is the sensed record's whole business.
    CHECK_FALSE(loaded_bay.sensed->material.has_value());
    CHECK_FALSE(loaded_bay.sensed->color_rgb.has_value());

    REQUIRE(loaded_bay.firmware.has_value());
    CHECK(loaded_bay.firmware->material == "PLA");
    CHECK(loaded_bay.firmware->brand == "Creality");
    REQUIRE(loaded_bay.firmware->color_rgb.has_value());
    CHECK(*loaded_bay.firmware->color_rgb == 0xED2C2Cu);
    CHECK(loaded_bay.firmware->spoolman_id == 7);
    // "Hyper PLA" is which product the bay holds, not what a spool is called.
    CHECK(loaded_bay.firmware->product_name == "Hyper PLA");
    CHECK_FALSE(loaded_bay.firmware->spool_name.has_value());
    // The box weighs nothing, so nothing meters this lane.
    CHECK_FALSE(loaded_bay.metered.has_value());

    // The firmware's "None" is its absence marker on every text field, and the
    // colour it pairs with it is not six hex digits either.
    const auto empty_bay = lane_sources(harness.lane(1));
    REQUIRE(empty_bay.sensed.has_value());
    REQUIRE(empty_bay.sensed->present.has_value());
    CHECK(*empty_bay.sensed->present == false);
    // Filed even with nothing in it, so "the box read no tag" and "no
    // translation ran" stay distinguishable.
    REQUIRE(empty_bay.firmware.has_value());
    CHECK_FALSE(empty_bay.firmware->material.has_value());
    CHECK_FALSE(empty_bay.firmware->brand.has_value());
    CHECK_FALSE(empty_bay.firmware->product_name.has_value());
    CHECK_FALSE(empty_bay.firmware->color_rgb.has_value());
    CHECK_FALSE(empty_bay.firmware->spoolman_id.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "a CFS frame that names one unit leaves the others standing",
                 "[lane][ingest][cfs]") {
    CfsHarness harness;

    feed_cfs_box(*harness,
                 stock_box("T1", nlohmann::json{{"vender", nlohmann::json::array({"Creality"})},
                                                {"remain_len", nlohmann::json::array({"100"})},
                                                {"color_value", nlohmann::json::array({"0ED2C2C"})},
                                                {"material_type", nlohmann::json::array({"-1"})}}));

    const auto first_unit = lane_sources(harness.lane(0));
    REQUIRE(first_unit.sensed.has_value());
    REQUIRE(first_unit.sensed->present.has_value());
    CHECK(*first_unit.sensed->present == true);
    REQUIRE(first_unit.firmware.has_value());
    REQUIRE(first_unit.firmware->color_rgb.has_value());
    CHECK(*first_unit.firmware->color_rgb == 0xED2C2Cu);
    CHECK(first_unit.firmware->brand == "Creality");

    // The next frame is about the second unit only. The box said nothing about
    // the first, and one ingest replaces a source's record whole, so filing an
    // empty record for the bays it did not mention would erase live readings.
    feed_cfs_box(*harness,
                 stock_box("T2", nlohmann::json{{"vender", nlohmann::json::array({"Xplorer"})},
                                                {"remain_len", nlohmann::json::array({"80"})},
                                                {"color_value", nlohmann::json::array({"0112233"})},
                                                {"material_type", nlohmann::json::array({"-1"})}}));

    // The first unit's lanes first, and with no REQUIRE above them: the failure
    // this case exists for is the second unit's readings landing on the first
    // unit's lanes, and an abort on "lane 4 is empty" would report the symptom
    // three assertions before the cause.
    const auto still = lane_sources(harness.lane(0));
    const bool the_first_unit_lost_its_reading =
        !still.sensed.has_value() || !still.sensed->present.has_value() || !*still.sensed->present;
    CHECK_FALSE(the_first_unit_lost_its_reading);
    const bool the_first_unit_took_the_second_units_colour =
        still.firmware.has_value() && still.firmware->color_rgb.has_value() &&
        *still.firmware->color_rgb != 0xED2C2Cu;
    CHECK_FALSE(the_first_unit_took_the_second_units_colour);
    const bool the_first_unit_took_the_second_units_brand =
        still.firmware.has_value() && still.firmware->brand == "Xplorer";
    CHECK_FALSE(the_first_unit_took_the_second_units_brand);
    REQUIRE(still.firmware.has_value());
    REQUIRE(still.firmware->color_rgb.has_value());
    CHECK(*still.firmware->color_rgb == 0xED2C2Cu);

    const auto second_unit = lane_sources(harness.lane(4));
    REQUIRE(second_unit.firmware.has_value());
    REQUIRE(second_unit.firmware->color_rgb.has_value());
    CHECK(*second_unit.firmware->color_rgb == 0x112233u);
    CHECK(second_unit.firmware->brand == "Xplorer");
}

// --- ACE ---------------------------------------------------------------

TEST_CASE_METHOD(LVGLTestFixture, "both ACE parsers split slot status from slot metadata",
                 "[lane][ingest][ace]") {
    // The REST bridge is a second parser with its own key ladder: `material` before `type`.
    for (const bool rest : {false, true}) {
        CAPTURE(rest);
        AceHarness harness(nullptr, nullptr);
        const nlohmann::json slots{
            {"slots",
             nlohmann::json::array({nlohmann::json{{"status", "ready"},
                                                   {"color", "#ED2C2C"},
                                                   {rest ? "material" : "type", "PETG"}},
                                    nlohmann::json{{"status", "empty"}, {"color", {0, 0, 0}}}})}};
        if (rest) {
            AceTestAccess::parse_slots(*harness, slots);
        } else {
            feed_ace(*harness, slots);
        }

        const auto slot0 = lane_sources(harness.lane(0));
        REQUIRE(slot0.sensed.has_value());
        CHECK(slot0.sensed->present == std::optional<bool>(true));
        CHECK_FALSE(slot0.sensed->color_rgb.has_value());
        REQUIRE(slot0.firmware.has_value());
        CHECK(slot0.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
        CHECK(slot0.firmware->material == "PETG");
        CHECK_FALSE(slot0.metered.has_value());
        CHECK_FALSE(slot0.spoolman.has_value());

        const auto slot1 = lane_sources(harness.lane(1));
        REQUIRE(slot1.sensed.has_value());
        CHECK(slot1.sensed->present == std::optional<bool>(false));
        REQUIRE(slot1.firmware.has_value());
        CHECK_FALSE(slot1.firmware->material.has_value());
        // The subscription reports [0,0,0] for an empty slot, which is a reading of black.
        if (!rest) {
            CHECK(slot1.firmware->color_rgb == std::optional<uint32_t>(0u));
        }
    }
}

// Snapmaker

TEST_CASE_METHOD(LVGLTestFixture, "a Snapmaker tag that stops naming a material or vendor",
                 "[lane][ingest][snapmaker]") {
    SnapmakerHarness harness;
    auto read = [&](const nlohmann::json& entry) {
        feed_filament_detect(*harness, {{"state", {1}}, {"info", nlohmann::json::array({entry})}},
                             {{"extruder0", {{"filament_detected", true}}}});
        return lane_sources(harness.lane(0));
    };

    // A NONE tag states no identity; the port sensor still sees filament.
    const auto untagged = read({{"MAIN_TYPE", "NONE"}});
    REQUIRE(untagged.sensed.has_value());
    CHECK(untagged.sensed->present == std::optional<bool>(true));
    CHECK_FALSE(untagged.firmware.has_value());

    read({{"MAIN_TYPE", "PLA"}, {"MANUFACTURER", "Snapmaker"}, {"SUB_TYPE", "Silk"}});
    REQUIRE(harness->get_slot_info(0).brand == "Snapmaker");
    REQUIRE(harness->get_slot_info(0).spool_name == "Silk");

    // "NONE" retracts the record's vendor and the spool name. SlotInfo's brand stays, because
    // print_task_config restates the vendor on its own.
    const auto spelled =
        read({{"MAIN_TYPE", "PLA"}, {"MANUFACTURER", "NONE"}, {"SUB_TYPE", "NONE"}});
    CHECK(spelled.firmware->material == "PLA");
    CHECK_FALSE(spelled.firmware->brand.has_value());
    CHECK_FALSE(spelled.firmware->product_name.has_value());
    CHECK(harness->get_slot_info(0).brand == "Snapmaker");
    CHECK(harness->get_slot_info(0).spool_name.empty());

    // An absent key blanks both layers.
    const auto absent = read({{"MAIN_TYPE", "PLA"}});
    CHECK(absent.firmware->material == "PLA");
    CHECK_FALSE(absent.firmware->brand.has_value());
    CHECK_FALSE(absent.firmware->product_name.has_value());
    CHECK(harness->get_slot_info(0).brand.empty());
    CHECK(harness->get_slot_info(0).spool_name.empty());
}

// Tool changer

TEST_CASE_METHOD(LVGLTestFixture, "a tool changer senses docking and declares nothing",
                 "[lane][ingest][toolchanger]") {
    ToolChangerHarness harness(nullptr, nullptr);
    harness->set_discovered_tools({"T0", "T1", "T2"});
    harness->set_tool_sensor(helix::toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    // AmsState hands a backend its tool list before add_backend() stamps an index, so drop what
    // that filed and drive a real status frame.
    helix::ams::reset_lane_sources();
    REQUIRE_FALSE(lane_sources(harness.lane(0)).sensed.has_value());

    // T1 is on the head and T2's dock reads vacant: that hot end is out of the machine.
    feed_toolchanger(*harness, {{"medusahc",
                                 {{"operation", "idle"},
                                  {"current_tool", 1},
                                  {"sensors", {{"e", 1}, {"t0", 1}, {"t1", 0}, {"t2", 0}}}}}});

    REQUIRE(harness->get_slot_info(2).status == helix::SlotStatus::EMPTY);
    // initialize_tools() puts the tool's name in spool_name, which is no reading.
    CHECK(harness->get_slot_info(0).spool_name == "T0");
    for (int tool = 0; tool < 3; ++tool) {
        CAPTURE(tool);
        const auto lane = lane_sources(harness.lane(tool));
        REQUIRE(lane.sensed.has_value());
        CHECK(lane.sensed->tool_docked == std::optional<bool>(tool != 2));
        CHECK_FALSE(lane.sensed->present.has_value());
        CHECK_FALSE(lane.firmware.has_value());
    }
}

// QIDI Box

TEST_CASE_METHOD(LVGLTestFixture, "Qidi's saved ids resolve through its current tables",
                 "[lane][ingest][qidi]") {
    QidiHarness harness;
    QidiBoxTestAccess::apply_filas_list(*harness, filas_list(12, "PETG", 5, "#ED2C2C", 3, "QIDI"));
    const nlohmann::json vars{{"box_count", 1},    {"filament_slot0", 12}, {"color_slot0", 5},
                              {"vendor_slot0", 3}, {"filament_slot1", 77}, {"color_slot1", 88},
                              {"vendor_slot1", 99}};
    fire_vars(*harness, vars);

    const auto lane = lane_sources(harness.lane(0));
    REQUIRE(lane.firmware.has_value());
    CHECK(lane.firmware->material == "PETG");
    CHECK(lane.firmware->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(lane.firmware->brand == "QIDI");
    // Saved variables say what a slot was told it holds, never whether it does.
    CHECK_FALSE(lane.firmware->present.has_value());

    auto expect_nothing = [&](int slot) {
        const auto unresolved = lane_sources(harness.lane(slot));
        REQUIRE(unresolved.firmware.has_value());
        CHECK_FALSE(unresolved.firmware->material.has_value());
        CHECK_FALSE(unresolved.firmware->color_rgb.has_value());
        CHECK_FALSE(unresolved.firmware->brand.has_value());
    };
    // Ids naming rows the tables lack resolve to nothing.
    expect_nothing(1);

    // A reload drops every row the ids name. SlotInfo keeps the old values; the record must not.
    QidiBoxTestAccess::apply_filas_list(*harness, filas_list(40, "ABS", 9, "#00FF00", 8, "Elegoo"));
    fire_vars(*harness, vars);
    REQUIRE(harness->get_slot_info(0).material == "PETG");
    REQUIRE(harness->get_slot_info(0).brand == "QIDI");
    expect_nothing(0);
}

namespace {

struct SwapRow {
    const char* name;
    bool tables;
    nlohmann::json after;
    bool override_kept;
    const char* material;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "only a changed spool id clears a Qidi override",
                 "[lane][ingest][qidi][1710]") {
    const std::vector<SwapRow> rows = {
        // The vendor row is the Box's table, not something the spool carries.
        {"vendor alone, tables loaded",
         true,
         {{"box_count", 1}, {"filament_slot0", 12}, {"color_slot0", 5}, {"vendor_slot0", 8}},
         true,
         "PETG"},
        // A swap clears even when the config fetch is late.
        {"new ids, no tables",
         false,
         {{"box_count", 1}, {"filament_slot0", 40}, {"color_slot0", 9}},
         false,
         nullptr},
        {"same ids, no tables",
         false,
         {{"box_count", 1}, {"filament_slot0", 12}, {"color_slot0", 5}, {"vendor_slot0", 8}},
         true,
         nullptr},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        QidiHarness harness;
        ToastRecorder toasts;
        if (row.tables) {
            QidiBoxTestAccess::apply_filas_list(*harness, qidi_tables());
        }
        fire_vars(
            *harness,
            {{"box_count", 1}, {"filament_slot0", 12}, {"color_slot0", 5}, {"vendor_slot0", 3}});
        // An edit needs the tables to name its rows, so without them the record stands in for
        // one written before the fetch failed.
        if (row.tables) {
            edit_details(*harness);
        } else {
            helix::ams::FilamentSlotOverride record;
            record.material = "PETG Basic";
            record.color_rgb = 0xED2C2Cu;
            record.color_set = true;
            record.brand = "QIDI";
            QidiBoxTestAccess::seed_override(*harness, 0, record);
        }

        fire_vars(*harness, row.after);
        helix::ui::UpdateQueue::instance().drain();

        const auto kept = QidiBoxTestAccess::get_override(*harness, 0);
        CHECK(kept.has_value() == row.override_kept);
        CHECK(toasts.messages.empty());
        if (row.tables) {
            CHECK(harness->get_slot_info(0).material == row.material);
            CHECK(harness->get_slot_info(0).brand == "Elegoo");
        } else if (row.override_kept) {
            REQUIRE(kept.has_value());
            CHECK(kept->material == "PETG Basic");
        } else {
            CHECK(harness->get_slot_info(0).material != "PETG Basic");
        }
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a Qidi fingerprint stored with a vendor component folds to two",
                 "[lane][ingest][qidi][1710]") {
    CHECK(QidiBoxTestAccess::normalize_legacy_fingerprint("12|5|3") == "12|5");
    // Already the current shape, empty, or a value no build of ours wrote:
    // left exactly as found.
    CHECK(QidiBoxTestAccess::normalize_legacy_fingerprint("12|5") == "12|5");
    CHECK(QidiBoxTestAccess::normalize_legacy_fingerprint("").empty());
    CHECK(QidiBoxTestAccess::normalize_legacy_fingerprint("box") == "box");
}

// Tag readings: what each tag-reading backend keeps of the tag under an edit

using helix::ams::TagField;

TEST_CASE_METHOD(LVGLTestFixture, "a Snapmaker card's reading outlives a user's colour",
                 "[lane][snapmaker][tag_reading]") {
    SnapmakerHarness harness;
    snapmaker_idle(*harness); // an edit writes print_task_config only once a state is read
    const nlohmann::json card{
        {"state", nlohmann::json::array({1})},
        {"info", nlohmann::json::array({nlohmann::json{
                     {"MAIN_TYPE", "PLA"},
                     {"MANUFACTURER", "Snapmaker"},
                     {"SUB_TYPE", "Matte"},
                     {"ARGB_COLOR", 0xFFED2C2C},
                     {"HOTEND_MIN_TEMP", 190},
                     {"HOTEND_MAX_TEMP", 220},
                     {"BED_TEMP", 60},
                     {"WEIGHT", 1000},
                     {"COLOR_NUMS", 2},
                     {"RGB_1", 0xED2C2C},
                     {"RGB_2", 0x00FF00},
                     {"CARD_UID", nlohmann::json::array({144, 32, 196, 2})},
                 }})},
    };
    feed_filament_detect(*harness, card);

    const auto tag = harness->tag_reading(0);
    REQUIRE(tag.has_value());
    CHECK(tag->material == "PLA");
    CHECK(tag->brand == "Snapmaker");
    CHECK(tag->product_name == "Matte");
    CHECK(tag->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    CHECK(tag->multi_color_hexes == "#ED2C2C,#00FF00");
    CHECK(tag->nozzle_temp_min == std::optional<int>(190));
    CHECK(tag->nozzle_temp_max == std::optional<int>(220));
    CHECK(tag->bed_temp == std::optional<int>(60));
    CHECK(tag->total_weight_g == std::optional<float>(1000.0F));
    CHECK(harness->get_slot_info(0).multi_color_hexes == "#ED2C2C,#00FF00");
    CHECK(harness->tag_provenance(0).from_tag(TagField::Color));
    CHECK(harness->tag_provenance(0).from_tag(TagField::Material));

    // Picking one colour replaces the multi-colour, and the tag's next read
    // leaves the pick standing.
    auto edit = harness->get_slot_info(0);
    edit.color_rgb = 0x123456u;
    edit.multi_color_hexes.clear();
    helix::test::edit_slot_as_user(*harness, 0, edit);
    feed_filament_detect(*harness, card);

    const auto shown = harness->get_slot_info(0);
    CHECK(shown.color_rgb == 0x123456u);
    CHECK(shown.multi_color_hexes.empty());
    REQUIRE(harness->tag_reading(0).has_value());
    CHECK(harness->tag_reading(0)->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    const auto p = harness->tag_provenance(0);
    CHECK_FALSE(p.from_tag(TagField::Color));
    CHECK(p.from_tag(TagField::Material));

    const auto reset = helix::ams::reset_to_tag(shown, *harness->tag_reading(0));
    CHECK(reset.color_rgb == 0xED2C2Cu);
    CHECK(reset.multi_color_hexes == "#ED2C2C,#00FF00");
}

TEST_CASE_METHOD(LVGLTestFixture, "a CFS bay's tag reading outlives a user's edit",
                 "[lane][cfs][tag_reading]") {
    CfsHarness harness;
    const nlohmann::json box =
        stock_box("T1", nlohmann::json{{"vender", nlohmann::json::array({"Creality"})},
                                       {"remain_len", nlohmann::json::array({"100"})},
                                       {"color_value", nlohmann::json::array({"0ED2C2C"})},
                                       {"material_type", nlohmann::json::array({"101001"})}});
    feed_cfs_box(*harness, box);

    REQUIRE(harness->tag_reading(0).has_value());
    CHECK(harness->tag_reading(0)->material == "PLA");
    CHECK(harness->tag_provenance(0).from_tag(TagField::Brand));

    auto edit = harness->get_slot_info(0);
    edit.material = "ABS";
    edit.color_rgb = 0x00FF00u;
    helix::test::edit_slot_as_user(*harness, 0, edit);
    feed_cfs_box(*harness, box);

    const auto shown = harness->get_slot_info(0);
    REQUIRE(shown.material == "ABS");
    REQUIRE(shown.color_rgb == 0x00FF00u);
    const auto tag = harness->tag_reading(0);
    REQUIRE(tag.has_value());
    CHECK(tag->material == "PLA");
    CHECK(tag->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
    const auto p = harness->tag_provenance(0);
    CHECK_FALSE(p.from_tag(TagField::Material));
    CHECK_FALSE(p.from_tag(TagField::Color));
    CHECK(p.from_tag(TagField::Brand));

    const auto reset = helix::ams::reset_to_tag(shown, *tag);
    CHECK(reset.material == "PLA");
    CHECK(reset.color_rgb == 0xED2C2Cu);
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE keeps only an identified read as the tag's",
                 "[lane][ace][tag_reading]") {
    AceHarness harness(nullptr, nullptr);
    const auto frame = [](const nlohmann::json& rfid) {
        return nlohmann::json{
            {"slots", nlohmann::json::array({nlohmann::json{
                          {"status", "ready"},
                          {"color", nlohmann::json::array({237, 44, 44})},
                          {"type", "PETG"},
                          {"temp_min", 230},
                          {"temp_max", 250},
                          {"rfid", rfid},
                      }})},
        };
    };

    SECTION("an identified read is kept and outlives a user's edit") {
        feed_ace(*harness, frame(2));
        const auto tag = harness->tag_reading(0);
        REQUIRE(tag.has_value());
        CHECK(tag->material == "PETG");
        CHECK(tag->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
        CHECK(tag->nozzle_temp_max == std::optional<int>(250));

        auto edit = harness->get_slot_info(0);
        edit.color_rgb = 0x00FF00u;
        helix::test::edit_slot_as_user(*harness, 0, edit);
        feed_ace(*harness, frame(2));
        CHECK(harness->get_slot_info(0).color_rgb == 0x00FF00u);
        CHECK(harness->tag_reading(0)->color_rgb == std::optional<uint32_t>(0xED2C2Cu));
        CHECK_FALSE(harness->tag_provenance(0).from_tag(TagField::Color));
        CHECK(harness->tag_provenance(0).from_tag(TagField::Material));

        // A finished read that found no tag ends it.
        feed_ace(*harness, frame(1));
        CHECK_FALSE(harness->tag_reading(0).has_value());
    }
    SECTION("the hub's own memory is no tag") {
        feed_ace(*harness, frame(false));
        CHECK_FALSE(harness->tag_reading(0).has_value());
        feed_ace(*harness, frame(0));
        CHECK_FALSE(harness->tag_reading(0).has_value());
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE's REST bridge leaves a user's edit standing",
                 "[lane][ace][tag_reading]") {
    AceHarness harness(nullptr, nullptr);
    const nlohmann::json slots{
        {"slots", nlohmann::json::array({nlohmann::json{{"status", "ready"},
                                                        {"color", "#ED2C2C"},
                                                        {"material", "PETG"},
                                                        {"temp_min", 230},
                                                        {"temp_max", 250},
                                                        {"rfid", 2}}})},
    };
    AceTestAccess::parse_slots(*harness, slots);
    REQUIRE(harness->get_slot_info(0).color_rgb == 0xED2C2Cu);
    REQUIRE(harness->get_slot_info(0).nozzle_temp_max == 250);

    auto edit = harness->get_slot_info(0);
    edit.color_rgb = 0x00FF00u;
    edit.material = "ABS";
    edit.nozzle_temp_min = 240;
    edit.nozzle_temp_max = 260;
    helix::test::edit_slot_as_user(*harness, 0, edit);
    AceTestAccess::parse_slots(*harness, slots);

    const auto shown = harness->get_slot_info(0);
    CHECK(shown.color_rgb == 0x00FF00u);
    CHECK(shown.material == "ABS");
    CHECK(shown.nozzle_temp_min == 240);
    CHECK(shown.nozzle_temp_max == 260);
    REQUIRE(harness->tag_reading(0).has_value());
    CHECK(harness->tag_reading(0)->material == "PETG");
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE's REST bridge keeps the hub's temps under a colour edit",
                 "[lane][ace][tag_reading]") {
    AceHarness harness(nullptr, nullptr);
    const auto slots = [](int temp_min, int temp_max) {
        return nlohmann::json{
            {"slots", nlohmann::json::array({nlohmann::json{{"status", "ready"},
                                                            {"color", "#ED2C2C"},
                                                            {"material", "PETG"},
                                                            {"temp_min", temp_min},
                                                            {"temp_max", temp_max}}})},
        };
    };

    SECTION("a colour-only edit leaves the temperatures the hub's") {
        AceTestAccess::parse_slots(*harness, slots(230, 250));
        auto edit = harness->get_slot_info(0);
        edit.color_rgb = 0x00FF00u;
        helix::test::edit_slot_as_user(*harness, 0, edit);
        AceTestAccess::parse_slots(*harness, slots(235, 255));
        CHECK(harness->get_slot_info(0).nozzle_temp_min == 235);
        CHECK(harness->get_slot_info(0).nozzle_temp_max == 255);
    }
    SECTION("a record loaded at a restart leaves the temperatures the hub's") {
        // The stored record keeps a nozzle temperature for every edit, so it
        // is no declaration of one.
        helix::ams::FilamentSlotOverride ovr;
        ovr.material = "PETG";
        ovr.color_rgb = 0x00FF00u;
        ovr.color_set = true;
        ovr.nozzle_temp = 240;
        AceTestAccess::seed_override(*harness, 0, ovr);
        AceTestAccess::parse_slots(*harness, slots(235, 255));
        CHECK(harness->get_slot_info(0).nozzle_temp_min == 235);
        CHECK(harness->get_slot_info(0).nozzle_temp_max == 255);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a Snapmaker tag leaving takes its multi-colour with it",
                 "[lane][snapmaker][tag_reading]") {
    SnapmakerHarness harness;
    feed_filament_detect(*harness,
                         nlohmann::json{
                             {"state", nlohmann::json::array({1})},
                             {"info", nlohmann::json::array({nlohmann::json{
                                          {"MAIN_TYPE", "PLA"},
                                          {"ARGB_COLOR", 0xFFED2C2C},
                                          {"COLOR_NUMS", 2},
                                          {"RGB_1", 0xED2C2C},
                                          {"RGB_2", 0x00FF00},
                                          {"CARD_UID", nlohmann::json::array({1, 2, 3, 4})},
                                      }})},
                         });
    REQUIRE(harness->get_slot_info(0).multi_color_hexes == "#ED2C2C,#00FF00");

    feed_filament_detect(*harness, nlohmann::json{
                                       {"state", nlohmann::json::array({1})},
                                       {"info", nlohmann::json::array({nlohmann::json{
                                                    {"MAIN_TYPE", "NONE"},
                                                    {"CARD_UID", 0},
                                                }})},
                                   });
    CHECK(harness->get_slot_info(0).multi_color_hexes.empty());
    CHECK_FALSE(harness->tag_reading(0).has_value());

    // An entry with content but no card behind it is no tag reading either.
    feed_filament_detect(*harness,
                         {{"state", {1}},
                          {"info", nlohmann::json::array({nlohmann::json{{"MAIN_TYPE", "PLA"},
                                                                         {"VENDOR", "Generic"},
                                                                         {"ARGB_COLOR", 0xFFED2C2C},
                                                                         {"CARD_UID", 0}}})}});
    CHECK_FALSE(harness->tag_reading(0).has_value());
    CHECK_FALSE(harness->tag_provenance(0).any());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC's color scan is the lane's measurement, not a tag",
                 "[lane][afc][tag_reading][td1]") {
    AfcHarness harness(nullptr, nullptr);
    init_afc_lanes(*harness);
    feed_afc_lane(
        *harness, "lane1",
        nlohmann::json{{"color", "#FFFFFF"}, {"material", "PLA"}, {"td1_color", "FF8800"}});

    // The scan stays on the slot, where the editor's Measured row offers it.
    const helix::SlotInfo slot = harness->get_slot_info(0);
    REQUIRE(slot.has_scan());
    CHECK(*slot.scanned_color_rgb == 0xFF8800u);
    // With no tag on the lane there is nothing for the tag badge, Reset to Tag
    // or a tag-declared Spoolman link to act on.
    CHECK_FALSE(harness->tag_reading(0).has_value());
    CHECK_FALSE(harness->tag_provenance(0).any());
}
