// SPDX-License-Identifier: GPL-3.0-or-later
//
// Pure tests for the plugin-driven power-loss resume (include/plr_wizard.h):
// the bed and confirmation decisions, the wizard's step machine, and the
// readers for the plugin's server.helix.plr.* replies. No LVGL, no network.

#include "plr_plugin_rpc.h"
#include "plr_wizard.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PlrBedState;
using helix::PlrConfirmation;
using helix::PlrPlanView;
using helix::PlrWizardInputs;
using helix::PlrWizardStep;
using json = nlohmann::json;

namespace {

PlrPlanView plan_with_tier(int tier) {
    PlrPlanView plan;
    plan.tier = tier;
    plan.plan_id = "p1";
    plan.bed_target = 60.0f;
    plan.bed_current = 60.0f;
    plan.backend = helix::PlrPluginBackend::Generic;
    return plan;
}

PlrWizardInputs at(PlrWizardStep step, const PlrPlanView* plan) {
    PlrWizardInputs in;
    in.step = step;
    in.plan = plan;
    return in;
}

const std::vector<PlrConfirmation> kTier1All = {
    PlrConfirmation::PartAttached, PlrConfirmation::NozzleClear, PlrConfirmation::ZJogged};
const std::vector<PlrConfirmation> kTier2All = {PlrConfirmation::PartAttached,
                                                PlrConfirmation::ZConfirmed};

} // namespace

// plr_prepare_moves_head / plr_z_step_kind

TEST_CASE("plr_z_step_kind: the Z step says where prepare left the nozzle", "[plr][wizard]") {
    using helix::PlrPluginBackend;
    using helix::PlrZStepKind;

    PlrPlanView generic = plan_with_tier(2);
    CHECK(helix::plr_prepare_moves_head(generic));
    CHECK(helix::plr_z_step_kind(generic) == PlrZStepKind::ConfirmLifted);

    // QIDI's prepare only heats: the nozzle is still where the power cut left it.
    PlrPlanView qidi = plan_with_tier(2);
    qidi.backend = PlrPluginBackend::QidiPrintState;
    CHECK_FALSE(helix::plr_prepare_moves_head(qidi));
    CHECK(helix::plr_z_step_kind(qidi) == PlrZStepKind::ConfirmInPlace);

    // Tier 1 always jogs down to the part, whatever prepare did.
    PlrPlanView jog = plan_with_tier(1);
    CHECK(helix::plr_z_step_kind(jog) == PlrZStepKind::Jog);
    jog.backend = PlrPluginBackend::QidiPrintState;
    CHECK(helix::plr_z_step_kind(jog) == PlrZStepKind::Jog);

    PlrPlanView none = plan_with_tier(2);
    none.backend = PlrPluginBackend::None;
    CHECK_FALSE(helix::plr_prepare_moves_head(none));
}

TEST_CASE("plr_bed_decision: the edges of each band", "[plr][wizard]") {
    struct Row {
        float target, current;
        PlrBedState expected;
    };
    const Row rows[] = {
        {60.0f, 60.0f, PlrBedState::Ok},
        {60.0f, 55.0f, PlrBedState::Ok}, // within max_diff
        {60.0f, 54.9f, PlrBedState::NeedsWait},
        {60.0f, 60.0f - helix::kPlrColdBedDiffC, PlrBedState::NeedsWait},
        {60.0f, 49.9f, PlrBedState::ColdWarn},
        {60.0f, 70.0f, PlrBedState::Ok}, // above target is never cold
        {0.0f, 22.0f, PlrBedState::Ok},
    };
    for (const auto& row : rows) {
        CAPTURE(row.target, row.current);
        CHECK(helix::plr_bed_decision(row.target, row.current, 5.0f) == row.expected);
    }
}

TEST_CASE("plr confirmations: a commit needs every one its plan asks for", "[plr][wizard]") {
    using C = PlrConfirmation;
    struct Row {
        const char* name;
        int tier;
        std::vector<std::string> warnings;
        std::vector<C> plugin_requires;
        PlrBedState bed;
        std::vector<C> need;
    };
    const Row rows[] = {
        {"tier 1 jogs to the part", 1, {}, {}, PlrBedState::Ok, kTier1All},
        {"tier 1, bed still warming", 1, {}, {}, PlrBedState::NeedsWait, kTier1All},
        {"tier 1, cold bed",
         1,
         {},
         {},
         PlrBedState::ColdWarn,
         {C::PartAttached, C::NozzleClear, C::ZJogged, C::AcceptColdBed}},
        {"tier 2 trusts the held Z", 2, {}, {}, PlrBedState::Ok, kTier2All},
        {"warnings",
         2,
         {"layer_start", "mesh_unavailable"},
         {},
         PlrBedState::Ok,
         {C::PartAttached, C::ZConfirmed, C::AcceptNoMesh, C::AcceptNextLayer}},
        {"the plugin's own, no duplicates",
         2,
         {},
         {C::PartAttached, C::NozzleClear},
         PlrBedState::Ok,
         {C::PartAttached, C::ZConfirmed, C::NozzleClear}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PlrPlanView plan = plan_with_tier(row.tier);
        plan.warnings = row.warnings;
        plan.plugin_requires = row.plugin_requires;
        CHECK(helix::plr_required_confirmations(plan, row.bed) == row.need);
        CHECK(helix::plr_commit_allowed(plan, row.need, row.bed));
        for (size_t i = 0; i < row.need.size(); ++i) {
            std::vector<C> missing = row.need;
            missing.erase(missing.begin() + i);
            CAPTURE(i);
            CHECK_FALSE(helix::plr_commit_allowed(plan, missing, row.bed));
        }
    }

    // Tier 2's answer does not stand in for tier 1's jog.
    CHECK_FALSE(helix::plr_commit_allowed(
        plan_with_tier(1), {C::PartAttached, C::NozzleClear, C::ZConfirmed}, PlrBedState::Ok));
    // A tier that cannot resume needs nothing because it never commits.
    CHECK(helix::plr_required_confirmations(plan_with_tier(0), PlrBedState::Ok).empty());
    CHECK(helix::plr_required_confirmations(plan_with_tier(3), PlrBedState::Ok).empty());
    CHECK_FALSE(helix::plr_commit_allowed(plan_with_tier(0), kTier2All, PlrBedState::Ok));
    PlrPlanView unknown = plan_with_tier(2);
    unknown.unsatisfiable = true;
    CHECK_FALSE(helix::plr_commit_allowed(unknown, kTier2All, PlrBedState::Ok));
    PlrPlanView no_id = plan_with_tier(2);
    no_id.plan_id.clear();
    CHECK_FALSE(helix::plr_commit_allowed(no_id, kTier2All, PlrBedState::Ok));

    // Everything but the Z answer is asked before anything moves.
    PlrPlanView jog = plan_with_tier(1);
    jog.warnings = {"mesh_unavailable"};
    CHECK(helix::plr_check_confirmations(jog, PlrBedState::ColdWarn) ==
          std::vector<C>{C::PartAttached, C::NozzleClear, C::AcceptNoMesh, C::AcceptColdBed});
    CHECK(std::string(helix::plr_confirmation_name(C::AcceptNextLayer)) == "accept_next_layer");
}

TEST_CASE("plr_next_wizard_step: each step advances only on what it waits for", "[plr][wizard]") {
    using S = PlrWizardStep;
    PlrPlanView plan = plan_with_tier(2);
    PlrPlanView unknown = plan_with_tier(2);
    unknown.unsatisfiable = true;
    const PlrPlanView tier0 = plan_with_tier(0);
    PlrPlanView jog = plan_with_tier(1);
    jog.warnings = {"mesh_unavailable"};
    const std::vector<PlrConfirmation> part = {PlrConfirmation::PartAttached};
    const std::vector<PlrConfirmation> no_mesh_answer = {PlrConfirmation::PartAttached,
                                                         PlrConfirmation::NozzleClear};
    std::vector<PlrConfirmation> mesh_answered = no_mesh_answer;
    mesh_answered.push_back(PlrConfirmation::AcceptNoMesh);
    struct Row {
        S step;
        const PlrPlanView* plan;
        std::vector<PlrConfirmation> given;
        bool rpc_ok;
        S next;
    };
    const Row rows[] = {
        {S::Offer, nullptr, {}, false, S::Offer},
        {S::Offer, &plan, {}, true, S::Checks},
        {S::Offer, &unknown, {}, true, S::Failed},
        {S::Offer, &tier0, {}, true, S::Failed},
        {S::Checks, &plan, {}, false, S::Checks},
        {S::Checks, &plan, part, false, S::Preparing},
        {S::Checks, &jog, no_mesh_answer, false, S::Checks},
        {S::Checks, &jog, mesh_answered, false, S::Preparing},
        {S::Preparing, &plan, {}, false, S::Preparing},
        {S::Preparing, &plan, {}, true, S::ZStep},
        {S::ZStep, &plan, part, false, S::ZStep},
        {S::ZStep, &plan, kTier2All, false, S::Committing},
        {S::ZStep, nullptr, kTier2All, false, S::Failed},
        {S::Committing, &plan, {}, false, S::Committing},
        {S::Committing, &plan, {}, true, S::Done},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.step), static_cast<int>(row.next), row.given.size());
        auto in = at(row.step, row.plan);
        in.given = row.given;
        in.rpc_ok = row.rpc_ok;
        CHECK(helix::plr_next_wizard_step(in) == row.next);
    }
}

TEST_CASE("plr_next_wizard_step: abort, lost connection and failed RPC never commit",
          "[plr][wizard]") {
    using S = PlrWizardStep;
    PlrPlanView plan = plan_with_tier(2);
    for (S s : {S::Offer, S::Checks, S::Preparing, S::ZStep, S::Committing}) {
        CAPTURE(static_cast<int>(s));
        auto in = at(s, &plan);
        in.rpc_ok = true;
        in.given = kTier2All;
        in.user_abort = true;
        CHECK(helix::plr_next_wizard_step(in) == S::Aborted);
        in.user_abort = false;
        in.connected = false;
        CHECK(helix::plr_next_wizard_step(in) == S::Failed);
    }
    for (S s : {S::Offer, S::Preparing, S::Committing}) {
        CAPTURE(static_cast<int>(s));
        auto in = at(s, &plan);
        in.rpc_failed = true;
        CHECK(helix::plr_next_wizard_step(in) == S::Failed);
    }
    // terminal steps stay put
    for (S s : {S::Done, S::Failed, S::Aborted}) {
        CAPTURE(static_cast<int>(s));
        auto in = at(s, &plan);
        in.connected = false;
        in.user_abort = true;
        in.rpc_ok = true;
        CHECK(helix::plr_next_wizard_step(in) == s);
    }
}

// Wire readers

TEST_CASE("plr_parse_plugin_status: the status reply", "[plr][wizard]") {
    json result = {{"saving", true},
                   {"storage",
                    {{"storage_class", "emmc"},
                     {"wear_tolerant", true},
                     {"source", "runtime"},
                     {"device", "mmcblk0"}}},
                   {"tier", 2},
                   {"backend", "generic"},
                   {"snapshot",
                    {{"job_id", "000012"},
                     {"filename", "dir/part.gcode"},
                     {"layer", 42},
                     {"z", 8.4},
                     {"saved_at", 1760000000.0},
                     {"age_s", 720.0}}},
                   {"offer", {{"available", true}, {"blocked_by", json::array()}}}};
    auto s = helix::plr_parse_plugin_status(result);
    CHECK(s.saving);
    CHECK(s.tier == 2);
    CHECK(s.backend == helix::PlrPluginBackend::Generic);
    REQUIRE(s.snapshot.has_value());
    CHECK(s.snapshot->filename == "dir/part.gcode");
    CHECK(s.snapshot->layer == 42);
    CHECK(s.snapshot->z == Catch::Approx(8.4));
    CHECK(s.snapshot->age_s == Catch::Approx(720.0));
    CHECK(s.offer_available);
    CHECK(s.blocked_by.empty());
}

TEST_CASE("plr_parse_plugin_status: blocked, malformed and backend names", "[plr][wizard]") {
    SECTION("blocked_by is read") {
        auto s = helix::plr_parse_plugin_status(json{
            {"backend", "qidi_print_state"},
            {"snapshot", nullptr},
            {"offer", {{"available", false}, {"blocked_by", {"too_early", "klippy_not_ready"}}}}});
        CHECK(s.backend == helix::PlrPluginBackend::QidiPrintState);
        CHECK_FALSE(s.snapshot.has_value());
        CHECK(s.blocked_by == std::vector<std::string>{"too_early", "klippy_not_ready"});
    }
    SECTION("an offer with no snapshot is no offer") {
        auto s = helix::plr_parse_plugin_status(
            json{{"backend", "generic"}, {"offer", {{"available", true}}}});
        CHECK_FALSE(s.offer_available);
    }
    SECTION("wrong types read as defaults and never throw") {
        auto s = helix::plr_parse_plugin_status(json{
            {"saving", json::object()}, {"tier", "two"}, {"backend", 7}, {"offer", "available"}});
        CHECK_FALSE(s.saving);
        CHECK(s.tier == 0);
        CHECK(s.backend == helix::PlrPluginBackend::None);
        CHECK_FALSE(s.offer_available);
        CHECK(helix::plr_parse_plugin_status(json::array()).backend ==
              helix::PlrPluginBackend::None);
    }
    CHECK(helix::plr_parse_plugin_backend("none") == helix::PlrPluginBackend::None);
}

TEST_CASE("plr_parse_plan_reply: the plan reply", "[plr][wizard]") {
    json result = {{"plan_id", "plan-7"},
                   {"filename", "part.gcode"},
                   {"method", "measured"},
                   {"resume_offset", 123456789012LL},
                   {"layer", 42},
                   {"z_gcode", 8.4},
                   {"z_physical", 8.52},
                   {"retrace_estimate_mm", 3.5},
                   {"bed", {{"target", 60}, {"current", 31.5}}},
                   {"restores", {"mesh", "pressure_advance"}},
                   {"warnings", {"mesh_unavailable"}},
                   {"requires", {"part_attached", "z_confirmed", "accept_no_mesh"}}};
    auto plan = helix::plr_parse_plan_reply(result);
    REQUIRE(plan.has_value());
    CHECK_FALSE(plan->pending);
    CHECK(plan->plan_id == "plan-7");
    CHECK(plan->method == "measured");
    CHECK(plan->resume_offset == 123456789012LL);
    CHECK(plan->layer == 42);
    CHECK(plan->z_gcode == Catch::Approx(8.4));
    CHECK(plan->bed_target == Catch::Approx(60.0f));
    CHECK(plan->bed_current == Catch::Approx(31.5f));
    CHECK(plan->warnings == std::vector<std::string>{"mesh_unavailable"});
    CHECK(plan->requires_confirmations ==
          std::vector<PlrConfirmation>{PlrConfirmation::PartAttached, PlrConfirmation::ZConfirmed,
                                       PlrConfirmation::AcceptNoMesh});
    CHECK(plan->unknown_requires.empty());
    CHECK_FALSE(plan->tier.has_value());

    auto view = helix::plr_plan_view(*plan, 2, helix::PlrPluginBackend::Generic);
    CHECK(view.tier == 2);
    CHECK(view.plan_id == "plan-7");
    CHECK(view.bed_current == Catch::Approx(31.5f));
    CHECK_FALSE(view.unsatisfiable);
    CHECK(helix::plr_plan_bed_state(view) == PlrBedState::ColdWarn);
}

TEST_CASE("plr_parse_plan_reply: pending, unknown requirements, plan tier", "[plr][wizard]") {
    SECTION("a long scan answers pending") {
        auto plan = helix::plr_parse_plan_reply(json{{"pending", true}});
        REQUIRE(plan.has_value());
        CHECK(plan->pending);
    }
    SECTION("a plan with no id is no plan") {
        CHECK_FALSE(helix::plr_parse_plan_reply(json{{"filename", "x.gcode"}}).has_value());
        CHECK_FALSE(helix::plr_parse_plan_reply(json("plan")).has_value());
    }
    SECTION("a requirement this app does not know makes the plan unsatisfiable") {
        auto plan = helix::plr_parse_plan_reply(
            json{{"plan_id", "p"}, {"requires", {"part_attached", "new_thing"}}});
        REQUIRE(plan.has_value());
        CHECK(plan->unknown_requires == std::vector<std::string>{"new_thing"});
        CHECK(helix::plr_plan_view(*plan, 2, helix::PlrPluginBackend::Generic).unsatisfiable);
    }
    SECTION("a tier in the plan outranks the status tier") {
        auto plan = helix::plr_parse_plan_reply(json{{"plan_id", "p"}, {"tier", 1}});
        REQUIRE(plan.has_value());
        CHECK(helix::plr_plan_view(*plan, 2, helix::PlrPluginBackend::Generic).tier == 1);
    }
}

TEST_CASE("plr_parse_progress_event and plan_ready read the notification payload",
          "[plr][wizard]") {
    json msg = {{"jsonrpc", "2.0"},
                {"method", "notify_plr_progress"},
                {"params", {{{"plan_id", "p1"}, {"step", "bed_wait"}, {"state", "running"}}}}};
    auto ev = helix::plr_parse_progress_event(msg);
    REQUIRE(ev.has_value());
    CHECK(ev->plan_id == "p1");
    CHECK(ev->step == "bed_wait");
    CHECK(ev->state == "running");
    CHECK_FALSE(helix::plr_parse_progress_event(json{{"params", json::array()}}).has_value());

    CHECK(helix::plr_parse_plan_ready(json{{"params", {{{"plan_id", "p9"}}}}}).plan_id == "p9");
    auto failed = helix::plr_parse_plan_ready(
        json{{"params", {{{"plan_id", "p9"}, {"error", "multi_material"}}}}});
    CHECK(failed.error == "multi_material");
    CHECK(helix::plr_parse_plan_ready(json::object()).plan_id.empty());
}

TEST_CASE("PLR prepare and commit outlast the plugin's longest heat waits", "[plr][wizard]") {
    // moonraker-plugin/helix_plr.py: BED_WAIT_TIMEOUT_S, CHAMBER_WAIT_TIMEOUT_S,
    // NOZZLE_WAIT_TIMEOUT_S. Both phases can run all three waits back to back.
    constexpr uint32_t kHeatWaitsMs = (20U + 45U + 10U) * 60U * 1000U;
    constexpr uint32_t kMotionMarginMs = 10U * 60U * 1000U;
    CHECK(helix::plr_rpc::kPrepareTimeoutMs >= kHeatWaitsMs + kMotionMarginMs);
    CHECK(helix::plr_rpc::kCommitTimeoutMs >= kHeatWaitsMs + kMotionMarginMs);
}
