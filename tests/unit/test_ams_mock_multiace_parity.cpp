// SPDX-License-Identifier: GPL-3.0-or-later

// The multiACE mock hardware (HELIX_MOCK_AMS=multiace) has to emit a frame the real backend
// reads, or a --test run of the multiACE UI means nothing.

#include "../helix_test_fixture.h"
#include "ams_backend_multiace.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "multiace_status.h"
#include "test_helpers/backend_harness.h"

#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// HELIX_MOCK_AMS=multiace (plus the MULTIACE_* knobs), restored on teardown.
class MultiaceMockEnv : public HelixTestFixture {
  public:
    MultiaceMockEnv(const char* mode = nullptr, const char* units = nullptr,
                    const char* kinds = nullptr, const char* feeder_heads = nullptr) {
        set("HELIX_MOCK_AMS", "multiace", ams_);
        set("HELIX_MOCK_MULTIACE_MODE", mode, mode_);
        set("HELIX_MOCK_MULTIACE_UNITS", units, units_);
        set("HELIX_MOCK_MULTIACE_KINDS", kinds, kinds_);
        set("HELIX_MOCK_MULTIACE_FEEDER_HEADS", feeder_heads, feeder_heads_);
    }
    ~MultiaceMockEnv() override {
        restore("HELIX_MOCK_AMS", ams_);
        restore("HELIX_MOCK_MULTIACE_MODE", mode_);
        restore("HELIX_MOCK_MULTIACE_UNITS", units_);
        restore("HELIX_MOCK_MULTIACE_KINDS", kinds_);
        restore("HELIX_MOCK_MULTIACE_FEEDER_HEADS", feeder_heads_);
    }

  private:
    struct EnvValue {
        bool present = false;
        std::string value;
    };
    void set(const char* name, const char* value, EnvValue& prev) {
        if (const char* old = std::getenv(name)) {
            prev = {true, old};
        }
        if (value) {
            setenv(name, value, 1);
        } else {
            unsetenv(name);
        }
    }
    void restore(const char* name, const EnvValue& prev) {
        if (prev.present) {
            setenv(name, prev.value.c_str(), 1);
        } else {
            unsetenv(name);
        }
    }
    EnvValue ams_, mode_, units_, kinds_, feeder_heads_;
};

} // namespace

TEST_CASE_METHOD(MultiaceMockEnv, "the real backend reads the mock's frame", "[multiace][mock]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);

    helix::test::StartedBackend<AmsBackendMultiAce> backend;
    backend.fire_status(json{{"ace", client.impl().multiace_status_json()}});

    const AmsSystemInfo info = backend.get_system_info();
    REQUIRE(info.units.size() == 2); // the heads plus ACE 1
    CHECK(info.total_slots == 8);
    CHECK(backend.get_unit_topology(1) == PathTopology::HUB);
    // The resting route names head 1: bays map to it and share its extruder.
    CHECK(backend.get_slot_info(multiace::bay_global(0, 0)).mapped_tool == 0);
    CHECK(backend.get_slot_info(multiace::bay_global(0, 0)).extruder_name == "extruder");
    CHECK(backend.upstream_slot(0) == std::optional<int>{multiace::bay_global(0, 0)});
    CHECK(backend.spool_display_number(0) ==
          backend.spool_display_number(multiace::bay_global(0, 0)));
}

namespace {
struct MultiaceMixedKindsEnv : MultiaceMockEnv {
    MultiaceMixedKindsEnv() : MultiaceMockEnv("multi", "4", "ace2k,v1,v2,cfs", "1,4") {}
};
} // namespace

TEST_CASE_METHOD(MultiaceMixedKindsEnv, "mock multiace serves each unit kind and feeder head",
                 "[multiace][mock]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    helix::test::StartedBackend<AmsBackendMultiAce> backend;
    backend.fire_status(json{{"ace", client.impl().multiace_status_json()}});
    const AmsSystemInfo info = backend.get_system_info();

    REQUIRE(info.units.size() == 5);
    CHECK(info.units[1].model == "ACE 2 Pro (ace2k)");
    CHECK(info.units[2].model == "ACE Pro");
    CHECK(info.units[3].model == "ACE 2 Pro");
    CHECK(info.units[4].model == "Creality CFS Nano");
    CHECK(info.units[4].name == "MMU 4");

    // Multi mode switches a head to its side feeder with head_manual; the
    // resting route goes to the first head still fed by the units.
    using helix::ui::LaneNoun;
    CHECK(backend.lane_noun_for(0) == LaneNoun::Feeder);
    CHECK(backend.lane_noun_for(1) == LaneNoun::Toolhead);
    CHECK(backend.lane_noun_for(3) == LaneNoun::Feeder);
    CHECK(backend.upstream_slot(1) == std::optional<int>{multiace::bay_global(0, 1)});
}
