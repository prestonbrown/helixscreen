// SPDX-License-Identifier: GPL-3.0-or-later
// The params the plugin-facing request builders send: the PLR actions
// (include/plr_plugin_rpc.h) and the file analysis request (include/file_analysis.h).

#include "../fake_moonraker_client.h"
#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "file_analysis.h"
#include "moonraker_api.h"
#include "plr_backend.h"
#include "plr_plugin_rpc.h"
#include "printer_state.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

struct PlrRpcFx : LVGLUITestFixture {
    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api{client, get_printer_state()};

    json params_of(const char* method) {
        const auto* call = client.last_rpc(method);
        REQUIRE(call != nullptr);
        return call->params;
    }
};

} // namespace

TEST_CASE_METHOD(PlrRpcFx, "plr_rpc: prepare, abort and the mesh include send their params",
                 "[plr][rpc]") {
    helix::plr_rpc::prepare(api, "plan-7", true, {}, {});
    CHECK(params_of(helix::kPlrPrepareRpc) ==
          json{{"plan_id", "plan-7"}, {"skip_chamber_wait", true}});

    helix::plr_rpc::prepare(api, "plan-8", false, {}, {});
    CHECK(params_of(helix::kPlrPrepareRpc) ==
          json{{"plan_id", "plan-8"}, {"skip_chamber_wait", false}});

    helix::plr_rpc::abort(api, "plan-9", {}, {});
    CHECK(params_of(helix::kPlrAbortRpc) == json{{"plan_id", "plan-9"}});

    helix::plr_rpc::mesh_include_action(api, true, {}, {});
    CHECK(params_of(helix::kPlrMeshIncludeRpc) == json{{"action", "add"}});
    helix::plr_rpc::mesh_include_action(api, false, {}, {});
    CHECK(params_of(helix::kPlrMeshIncludeRpc) == json{{"action", "remove"}});
}

TEST_CASE_METHOD(PlrRpcFx, "plr_rpc: a mesh-include reply carries the restart request and message",
                 "[plr][rpc]") {
    client.respond_to(helix::kPlrMeshIncludeRpc,
                      json{{"result",
                            {{"present", true},
                             {"changed", true},
                             {"restart_required", true},
                             {"message", "moved the include; restart Klipper"}}}});
    std::optional<helix::plr_rpc::MeshIncludeReply> got;
    helix::plr_rpc::mesh_include_action(
        api, true, [&got](const helix::plr_rpc::MeshIncludeReply& r) { got = r; }, {});
    REQUIRE(got.has_value());
    CHECK(got->present);
    CHECK(got->changed);
    CHECK(got->restart_required);
    CHECK(got->message == "moved the include; restart Klipper");

    got.reset();
    client.respond_to(helix::kPlrMeshIncludeRpc,
                      json{{"result", {{"present", true}, {"changed", true}}}});
    helix::plr_rpc::mesh_include_action(
        api, true, [&got](const helix::plr_rpc::MeshIncludeReply& r) { got = r; }, {});
    REQUIRE(got.has_value());
    CHECK_FALSE(got->restart_required);
    CHECK(got->message.empty());
}

TEST_CASE_METHOD(PlrRpcFx, "request_file_analysis: asks for the named file",
                 "[plugin_file_analysis]") {
    helix::request_file_analysis(&api, "dir/part.gcode", [](helix::FileAnalysisReply) {});
    CHECK(params_of(helix::kFileAnalysisRpc) == json{{"filename", "dir/part.gcode"}});
}
