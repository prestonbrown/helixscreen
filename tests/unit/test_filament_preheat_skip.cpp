// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// When a dispatch surface must not heat the hotend itself: the user's cold load setting, a
// backend that heats, or a stock macro that heats in its own body. The last two count only on
// the tier that actually runs; anywhere else a skipped preheat is a cold extrude.

#include "../lvgl_test_fixture.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "filament_database.h"
#include "filament_macro_profiles.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "filament_op_slot_resolver.h"
#include "printer_discovery.h"
#include "safety_settings_manager.h"
#include "standard_macros.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using helix::SlotInfo;
using helix::SlotStatus;
using helix::ui::FilamentOpPlan;
using helix::ui::FilamentTier;
using helix::ui::load_preheat_temp;
using helix::ui::PreheatSkip;
using helix::ui::resolve_load_preheat_material;

namespace {

/// AFC reports supports_auto_heat_on_load() == true.
class AutoHeatBackend : public helix::AmsBackendAfc {
  public:
    AutoHeatBackend() : helix::AmsBackendAfc(nullptr, nullptr) {}
};

/// Happy Hare does not override it, so it inherits the base "false".
class ColdBackend : public helix::AmsBackendHappyHare {
  public:
    ColdBackend() : helix::AmsBackendHappyHare(nullptr, nullptr) {}
};

FilamentOpPlan plan_at(FilamentTier tier) {
    FilamentOpPlan plan;
    plan.tier = tier;
    if (tier == FilamentTier::AmsBackend) {
        plan.ams_call = helix::ui::AmsCall::Load;
    }
    return plan;
}

/// Point the LoadFilament slot at whatever macros @p names describes.
void detect_with(std::initializer_list<const char*> names) {
    helix::PrinterDiscovery hardware;
    json objects = json::array({"extruder"});
    for (const char* n : names) {
        objects.push_back(std::string("gcode_macro ") + n);
    }
    hardware.parse_objects(objects);
    StandardMacros::instance().reset();
    StandardMacros::instance().init(hardware);
}

struct PreheatSkipFixture : public LVGLTestFixture {
    PreheatSkipFixture() {
        helix::SafetySettingsManager::instance().init_subjects();
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(false);
    }
    ~PreheatSkipFixture() {
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(false);
        StandardMacros::instance().reset();
    }
};

} // namespace

TEST_CASE_METHOD(PreheatSkipFixture, "preheat_skip_reason: who heats, by tier and operation",
                 "[filament][preheat][skip]") {
    using helix::ui::AmsCall;
    constexpr auto kAms = FilamentTier::AmsBackend;
    constexpr auto kMacro = FilamentTier::Macro;
    constexpr auto kRaw = FilamentTier::RawGcode;
    constexpr auto kLoadSlot = StandardMacroSlot::LoadFilament;
    constexpr auto kUnloadSlot = StandardMacroSlot::UnloadFilament;
    // Only AFC claims to heat on load; its TOOL_UNLOAD heats too.
    enum Kind { kNoBackend, kAfc, kHappyHare, kToolChanger, kCfs, kU1 };
    struct Row {
        const char* name;
        FilamentTier tier;
        AmsCall call;
        const char* macro;
        Kind backend;
        bool cold_allowed; // the user's own setting, which outranks every tier (#978)
        PreheatSkip want;
    };
    const Row rows[] = {
        {"user setting, backend", kAms, AmsCall::Load, "LOAD_FILAMENT", kHappyHare, true,
         PreheatSkip::UserOverride},
        {"user setting, macro", kMacro, AmsCall::Load, "LOAD_FILAMENT", kHappyHare, true,
         PreheatSkip::UserOverride},
        {"user setting, raw gcode", kRaw, AmsCall::Load, "LOAD_FILAMENT", kHappyHare, true,
         PreheatSkip::UserOverride},
        {"AFC load", kAms, AmsCall::Load, "LOAD_FILAMENT", kAfc, false,
         PreheatSkip::BackendSelfHeats},
        {"AFC swap", kAms, AmsCall::ChangeTool, "LOAD_FILAMENT", kAfc, false,
         PreheatSkip::BackendSelfHeats},
        {"AFC unload", kAms, AmsCall::Unload, "LOAD_FILAMENT", kAfc, false,
         PreheatSkip::BackendSelfHeats},
        {"AFC bypassed to the macro", kMacro, AmsCall::Load, "LOAD_FILAMENT", kAfc, false,
         PreheatSkip::None},
        {"Happy Hare load", kAms, AmsCall::Load, "LOAD_FILAMENT", kHappyHare, false,
         PreheatSkip::None},
        {"Happy Hare unload", kAms, AmsCall::Unload, "LOAD_FILAMENT", kHappyHare, false,
         PreheatSkip::None},
        {"no backend", kAms, AmsCall::Load, "LOAD_FILAMENT", kNoBackend, false, PreheatSkip::None},
        {"tool changer load", kAms, AmsCall::Load, "LOAD_FILAMENT", kToolChanger, false,
         PreheatSkip::None},
        // M604 commands its own temperature, but only where it is what runs.
        {"self-heating macro", kMacro, AmsCall::Load, "M604", kNoBackend, false,
         PreheatSkip::MacroSelfHeats},
        {"raw gcode beside it", kRaw, AmsCall::Load, "M604", kNoBackend, false, PreheatSkip::None},
        {"refused plan", FilamentTier::Refused, AmsCall::Load, "M604", kNoBackend, false,
         PreheatSkip::None},
        {"ordinary macro", kMacro, AmsCall::Load, "LOAD_FILAMENT", kNoBackend, false,
         PreheatSkip::None},
    };
    const auto make = [](Kind kind) -> std::unique_ptr<helix::AmsBackend> {
        switch (kind) {
        case kAfc:
            return std::make_unique<AutoHeatBackend>();
        case kHappyHare:
            return std::make_unique<ColdBackend>();
        case kToolChanger:
            return std::make_unique<helix::AmsBackendToolChanger>(nullptr, nullptr);
        case kCfs:
            return std::make_unique<helix::printer::AmsBackendCfs>(nullptr, nullptr);
        case kU1:
            return std::make_unique<helix::AmsBackendSnapmaker>(nullptr, nullptr);
        case kNoBackend:
            break;
        }
        return nullptr;
    };
    const auto reason = [&](const Row& row, int ams_arg) {
        detect_with({row.macro});
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(row.cold_allowed);
        FilamentOpPlan plan = plan_at(row.tier);
        plan.ams_call = row.call;
        plan.ams_arg = ams_arg;
        const auto backend = make(row.backend);
        const auto slot = row.call == AmsCall::Unload ? kUnloadSlot : kLoadSlot;
        return helix::ui::preheat_skip_reason(plan, slot, backend.get());
    };
    const int unset = FilamentOpPlan{}.ams_arg;
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(reason(row, unset) == row.want);
    }

    // No CFS unload script we send heats; the bypass one ends in a raw retract. The U1's
    // AUTO_FEEDING unload heats, and with no slot to name it runs the bare leaf, which does not.
    const Row cfs{"CFS unload", kAms,  AmsCall::Unload,  "LOAD_FILAMENT",
                  kCfs,         false, PreheatSkip::None};
    CHECK(reason(cfs, helix::ui::kExternalSpoolSlot) == PreheatSkip::None);
    CHECK(reason(cfs, 0) == PreheatSkip::None);
    const Row u1{"U1 unload", kAms,  AmsCall::Unload,  "LOAD_FILAMENT",
                 kU1,         false, PreheatSkip::None};
    CHECK(reason(u1, -1) == PreheatSkip::None);
    helix::AmsBackendSnapmaker snapmaker(nullptr, nullptr);
    CHECK(snapmaker.unload_heats_hotend(0));
    CHECK_FALSE(snapmaker.unload_heats_hotend(-1));
}

// needs_prerequisite_home

TEST_CASE_METHOD(PreheatSkipFixture, "needs_prerequisite_home: what runs decides whether we home",
                 "[filament][preheat][homing]") {
    // A user's own macro runs as it is (#1819); M604 opens with its own _CG28. A backend
    // composing either can add unguarded moves, so the backend tier inherits neither answer.
    const struct {
        const char* macro;
        StandardMacroSlot slot;
        FilamentTier tier;
        bool homed;
        bool home;
    } rows[] = {
        {"LOAD_FILAMENT", StandardMacroSlot::LoadFilament, FilamentTier::Macro, false, false},
        {"UNLOAD_FILAMENT", StandardMacroSlot::UnloadFilament, FilamentTier::Macro, false, false},
        {"M604", StandardMacroSlot::LoadFilament, FilamentTier::Macro, false, false},
        {"M604", StandardMacroSlot::LoadFilament, FilamentTier::AmsBackend, false, true},
        {"LOAD_FILAMENT", StandardMacroSlot::LoadFilament, FilamentTier::AmsBackend, false, true},
        {"LOAD_FILAMENT", StandardMacroSlot::LoadFilament, FilamentTier::AmsBackend, true, false},
    };
    // Happy Hare does not delegate homing to the printer.
    ColdBackend backend;
    for (const auto& row : rows) {
        CAPTURE(row.macro, row.homed, row.tier == FilamentTier::Macro);
        detect_with({row.macro});
        CHECK(helix::ui::needs_prerequisite_home(plan_at(row.tier), row.slot, &backend,
                                                 row.homed) == row.home);
    }
}

namespace {

SlotInfo lane(const std::string& material) {
    SlotInfo s;
    s.material = material;
    s.status = material.empty() ? SlotStatus::EMPTY : SlotStatus::AVAILABLE;
    return s;
}

/// The catalog's own recommended temp for a material.
int db_recommended(const std::string& material) {
    auto m = filament::find_material(material);
    REQUIRE(m.has_value());
    return m->nozzle_recommended();
}

} // namespace

// A load pushes cold filament through the melt zone, the highest-viscosity demand the hotend
// sees: at nozzle_min that grinds and jams.
TEST_CASE("Load preheat uses the recommended temp, not the bottom of the window",
          "[filament][preheat]") {
    auto petg = filament::find_material("PETG");
    REQUIRE(petg.has_value());
    CHECK(load_preheat_temp(*petg) == petg->nozzle_recommended());
    CHECK(load_preheat_temp(*petg) > petg->nozzle_min);
    CHECK(load_preheat_temp(*petg) <= petg->nozzle_max);

    // A picked catalog product heats to its own temp over the lane's: SUNLU PLA+ 2.0 in the
    // bundled catalog prints at 220. An unknown material heats to the lane's own minimum.
    SlotInfo picked = lane("PLA");
    picked.catalog_id = "sunlu-pla-plus-2-0";
    picked.nozzle_temp_min = 215;
    picked.nozzle_temp_max = 215;
    SlotInfo unknown = lane("Unobtainium-9000");
    unknown.nozzle_temp_min = 235;
    const SlotInfo named = lane("PETG");

    const std::pair<const SlotInfo*, int> rows[] = {
        {&named, db_recommended("PETG")}, {&picked, 220}, {&unknown, 235}};
    for (const auto& [slot, temp] : rows) {
        INFO(slot->material);
        const auto resolved = resolve_load_preheat_material(0, slot, nullptr);
        REQUIRE(resolved.has_value());
        CHECK(resolved->temp_c == temp);
    }
}

// A firmware-specific spelling says the body heats. A name any user could write says nothing,
// and guessing wrong means a cold extrude Klipper refuses.
TEST_CASE("macro_heats_hotend: only QIDI's stock load and unload heat in their own body",
          "[filament][preheat]") {
    for (const char* name : {"M604", "M603", "m604"}) {
        INFO(name);
        CHECK(helix::filament_macros::macro_heats_hotend(name));
    }
    for (const char* name : {"LOAD_FILAMENT", "UNLOAD_FILAMENT", "M701", "M702", ""}) {
        INFO(name);
        CHECK_FALSE(helix::filament_macros::macro_heats_hotend(name));
    }
}

TEST_CASE("prerequisite_home_needed: homes only for a backend or profile that needs it",
          "[filament][homing]") {
    struct Row {
        const char* what;
        FilamentTier tier;
        bool toolhead_homed;
        bool backend_delegates_homing;
        bool macro_needs_home_first;
        bool expect_home;
    };
    // An unrecognized macro is the user's own and runs as it is (#1819): its
    // body may only extrude, and a G28 in front of it leaves the head low.
    const Row row = GENERATE(values<Row>({
        {"unrecognized macro, unhomed", FilamentTier::Macro, false, false, false, false},
        {"profile needing a home, unhomed", FilamentTier::Macro, false, false, true, true},
        {"profile needing a home, already homed", FilamentTier::Macro, true, false, true, false},
        {"backend homing for itself, unhomed", FilamentTier::AmsBackend, false, false, false, true},
        {"backend delegating to the printer, unhomed", FilamentTier::AmsBackend, false, true, false,
         false},
        {"backend, already homed", FilamentTier::AmsBackend, true, false, false, false},
        {"profile claim does not reach the backend tier", FilamentTier::AmsBackend, false, true,
         true, false},
        {"backend claim does not reach the macro tier", FilamentTier::Macro, false, true, true,
         true},
        {"raw gcode, unhomed", FilamentTier::RawGcode, false, false, true, false},
        {"refused, unhomed", FilamentTier::Refused, false, false, true, false},
    }));
    INFO(row.what);
    CHECK(helix::ui::prerequisite_home_needed(row.tier, row.toolhead_homed,
                                              row.backend_delegates_homing,
                                              row.macro_needs_home_first) == row.expect_home);
}
