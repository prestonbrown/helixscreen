// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "filament_op_heater.h"
#include "nozzle_material_memory.h"
#include "printer_cache_registry.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::FilamentHeatOp;
using helix::ui::FilamentOpHeater;
using helix::ui::FilamentOpTicket;
using helix::ui::NozzleMaterialMemory;
using helix::ui::PreheatRequest;
using helix::ui::PreheatTarget;

// FilamentOpHeater heats for the material in the toolhead: the firmware's
//        loaded lane, else the last material it saw loaded, kept across a restart.

namespace {

/// A filament system whose firmware reports @c loaded as the lane in the toolhead.
class LoadedLaneBackend : public helix::AmsBackendMock {
  public:
    LoadedLaneBackend() : helix::AmsBackendMock(4) {}
    helix::SlotInfo get_slot_info(int slot_index) const override {
        // Only the material, so its temperature is the catalog's, as temp_of() reads it.
        helix::SlotInfo info;
        info.slot_index = slot_index;
        info.global_index = slot_index;
        info.mapped_tool = helix::AmsBackendMock::get_slot_info(slot_index).mapped_tool;
        info.material =
            slot_index < static_cast<int>(materials.size()) ? materials[slot_index] : "";
        return info;
    }
    bool slot_is_actively_loaded(int slot_index) const override {
        return slot_index == loaded;
    }
    int loaded = -1;
    std::vector<std::string> materials{"ASA", "PLA", "PLA", "PLA"};
};

class NozzleMaterialFixture : public LVGLTestFixture {
  public:
    NozzleMaterialFixture() {
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder"});
        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().clear_backends();
        helix::AmsState::instance().clear_external_spool_info();
        state.update_from_status({{"print_stats", {{"state", "standby"}}}});
        drain();
    }

    ~NozzleMaterialFixture() override {
        helix::AmsState::instance().clear_backends();
        helix::AmsState::instance().clear_external_spool_info();
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void feed_nozzle(double actual_c, double target_c) {
        state.update_from_status({{"extruder", {{"temperature", actual_c}, {"target", target_c}}}});
        drain();
    }

    LoadedLaneBackend* install_backend() {
        auto owned = std::make_unique<LoadedLaneBackend>();
        LoadedLaneBackend* backend = owned.get();
        helix::AmsState::instance().set_backend(std::move(owned));
        drain();
        return backend;
    }

    static void set_spool(const char* material) {
        helix::SlotInfo spool;
        spool.material = material;
        helix::AmsStateTestAccess::seed_external_spool(spool);
    }

    /// A heater whose memory persists in @c stored, as the config holds it.
    std::unique_ptr<FilamentOpHeater> make_heater() {
        FilamentOpHeater::MaterialStore store;
        store.load = [this]() { return stored; };
        store.save = [this](const std::string& text) { stored = text; };
        return std::make_unique<FilamentOpHeater>(state, FilamentOpHeater::Clock{},
                                                  std::move(store));
    }

    /// The temperature @p op on @p slot waits for, from a cold nozzle.
    static int wait_for(FilamentOpHeater& heater, FilamentHeatOp op, int slot) {
        int waited = 0;
        PreheatRequest req;
        req.op = op;
        req.slot = slot;
        req.announce = false;
        req.run = [](FilamentOpTicket) {};
        req.on_progress = [&waited](const helix::ui::PreheatProgress& p) {
            if (p.phase == helix::ui::PreheatPhase::Heating) {
                waited = p.target_c;
            }
        };
        REQUIRE(heater.run_after_preheat(std::move(req)) == FilamentOpHeater::Outcome::Heating);
        heater.cancel();
        return waited;
    }

    /// Run @p op on @p slot on a nozzle hot enough for anything; its ticket.
    FilamentOpTicket run_hot(FilamentOpHeater& heater, FilamentHeatOp op, int slot) {
        feed_nozzle(300, 0);
        FilamentOpTicket ticket = 0;
        PreheatRequest req;
        req.op = op;
        req.slot = slot;
        req.announce = false;
        req.run = [&ticket](FilamentOpTicket t) { ticket = t; };
        REQUIRE(heater.run_after_preheat(std::move(req)) == FilamentOpHeater::Outcome::Ran);
        REQUIRE(ticket != 0);
        return ticket;
    }

    static int temp_of(const char* material) {
        helix::SlotInfo slot;
        slot.material = material;
        const auto target = helix::ui::resolve_load_preheat_material(0, &slot, nullptr);
        REQUIRE(target);
        return target->temp_c;
    }

    static int material_c(FilamentOpHeater& heater, FilamentHeatOp op, int slot) {
        const auto material = heater.material_for_op(op, slot, std::nullopt);
        REQUIRE(material);
        return material->temp_c;
    }

    helix::PrinterState state;
    std::string stored;
};

} // namespace

TEST_CASE_METHOD(NozzleMaterialFixture,
                 "ASA in the nozzle: a swap to a PLA lane heats for ASA, an empty head for PLA",
                 "[filament][preheat][nozzle_material]") {
    REQUIRE(temp_of("ASA") > temp_of("PLA"));
    LoadedLaneBackend* backend = install_backend();
    auto heater = make_heater();
    feed_nozzle(25, 0);

    SECTION("the firmware reports the ASA lane loaded") {
        backend->loaded = 0;
        CHECK(wait_for(*heater, FilamentHeatOp::Load, 1) == temp_of("ASA"));
        CHECK(wait_for(*heater, FilamentHeatOp::Unload, 1) == temp_of("ASA"));
    }
    SECTION("nothing is loaded") {
        CHECK(wait_for(*heater, FilamentHeatOp::Load, 1) == temp_of("PLA"));
    }
}

TEST_CASE_METHOD(NozzleMaterialFixture,
                 "A purge after a swap reaches the outgoing material until a purge succeeds",
                 "[filament][preheat][nozzle_material]") {
    LoadedLaneBackend* backend = install_backend();
    auto heater = make_heater();
    backend->loaded = 0;
    CHECK(material_c(*heater, FilamentHeatOp::Purge, 0) == temp_of("ASA"));

    // The swap ran elsewhere: the firmware now reports the PLA lane.
    backend->loaded = 1;
    CHECK(material_c(*heater, FilamentHeatOp::Retract, 1) == temp_of("PLA"));
    CHECK(material_c(*heater, FilamentHeatOp::Purge, 1) == temp_of("ASA"));

    SECTION("a failed purge leaves the residue") {
        heater->op_failed(run_hot(*heater, FilamentHeatOp::Purge, 1));
        CHECK(material_c(*heater, FilamentHeatOp::Purge, 1) == temp_of("ASA"));
    }
    SECTION("a purge that succeeds clears it") {
        heater->op_succeeded(run_hot(*heater, FilamentHeatOp::Purge, 1));
        CHECK(material_c(*heater, FilamentHeatOp::Purge, 1) == temp_of("PLA"));
    }
}

TEST_CASE_METHOD(NozzleMaterialFixture,
                 "With no filament system the last load is remembered across a restart",
                 "[filament][preheat][nozzle_material]") {
    set_spool("ASA");
    {
        auto first = make_heater();
        const FilamentOpTicket load = run_hot(*first, FilamentHeatOp::Load, -1);
        first->op_succeeded(load);
    }
    // The spool assignment moves on to the next spool before it is loaded.
    set_spool("PLA");

    auto heater = make_heater();
    CHECK(material_c(*heater, FilamentHeatOp::Unload, -1) == temp_of("ASA"));
    CHECK(material_c(*heater, FilamentHeatOp::Load, -1) == temp_of("ASA"));

    SECTION("a failed unload changes nothing") {
        heater->op_failed(run_hot(*heater, FilamentHeatOp::Unload, -1));
        CHECK(material_c(*heater, FilamentHeatOp::Load, -1) == temp_of("ASA"));
    }
    SECTION("after the unload, the load heats for the new spool and the purge for the old") {
        heater->op_succeeded(run_hot(*heater, FilamentHeatOp::Unload, -1));
        CHECK(material_c(*heater, FilamentHeatOp::Load, -1) == temp_of("PLA"));
        heater->op_succeeded(run_hot(*heater, FilamentHeatOp::Load, -1));
        CHECK(material_c(*heater, FilamentHeatOp::Purge, -1) == temp_of("ASA"));
    }
}

namespace {

void bump_slots_version() {
    lv_subject_t* version = helix::AmsState::instance().get_slots_version_subject();
    lv_subject_set_int(version, lv_subject_get_int(version) + 1);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(NozzleMaterialFixture,
                 "After a printer switch the old backend's lanes reach no printer's record",
                 "[filament][preheat][nozzle_material]") {
    LoadedLaneBackend* backend = install_backend();
    backend->loaded = 0;
    std::map<std::string, std::string> per_printer;
    std::string active = "old";
    FilamentOpHeater::MaterialStore store;
    store.load = [&]() { return per_printer[active]; };
    store.save = [&](const std::string& text) { per_printer[active] = text; };
    FilamentOpHeater heater(state, FilamentOpHeater::Clock{}, std::move(store));
    CHECK(material_c(heater, FilamentHeatOp::Purge, 0) == temp_of("ASA"));
    REQUIRE_FALSE(per_printer["old"].empty());

    // Config::df() moves first; the old backend is torn down after.
    active = "new";
    helix::PrinterCacheRegistry::instance().invalidate_all();
    backend->loaded = 1;
    bump_slots_version();
    CHECK(per_printer["new"].empty());
}

TEST_CASE_METHOD(NozzleMaterialFixture,
                 "The heater watches AmsState's lanes again once they are rebuilt",
                 "[filament][preheat][nozzle_material]") {
    LoadedLaneBackend* backend = install_backend();
    auto heater = make_heater();
    backend->loaded = 0;
    CHECK(material_c(*heater, FilamentHeatOp::Purge, 0) == temp_of("ASA"));

    // Tearing the subjects down drops the backend with them.
    auto& ams = helix::AmsState::instance();
    ams.deinit_subjects();
    ams.init_subjects(true);
    backend = install_backend();
    backend->loaded = 0;
    CHECK(material_c(*heater, FilamentHeatOp::Purge, 0) == temp_of("ASA"));

    // A swap the heater hears of only through the rebuilt subject.
    backend->loaded = 1;
    bump_slots_version();
    const helix::ui::NozzleMaterialMemory memory = heater->nozzle_materials();
    const auto* head = memory.find("extruder");
    REQUIRE(head);
    REQUIRE(head->last);
    CHECK(head->last->material_name == "PLA");
}

// The material a filament op heats for: the hottest one it melts, and the
//        per-heater memory of what went through the melt zone.

namespace {

const PreheatTarget kPla{210, "PLA"};
const PreheatTarget kPetg{240, "PETG"};
const PreheatTarget kAsa{255, "ASA"};

std::optional<int> temp_of(const std::optional<PreheatTarget>& m) {
    return m ? std::optional<int>(m->temp_c) : std::nullopt;
}

} // namespace

TEST_CASE("NozzleMaterialMemory: survives its JSON round trip",
          "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", kAsa, -1);
    memory.note_loaded("extruder", kPla, -1);
    memory.note_loaded("extruder1", kPetg, -1);
    memory.note_unloaded("extruder1");

    const NozzleMaterialMemory back = NozzleMaterialMemory::from_json(memory.to_json());
    CHECK(back == memory);
    CHECK(temp_of(back.in_nozzle("extruder", std::nullopt)) == 210);
    CHECK(temp_of(back.find("extruder")->outgoing) == 255);
    CHECK_FALSE(back.in_nozzle("extruder1", std::nullopt));

    CHECK(NozzleMaterialMemory::from_json("") == NozzleMaterialMemory{});
    CHECK(NozzleMaterialMemory::from_json("not json") == NozzleMaterialMemory{});
    CHECK(NozzleMaterialMemory::from_json(R"({"extruder":{"last":{"temp_c":0}}})") ==
          NozzleMaterialMemory{});
}
