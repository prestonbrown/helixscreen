// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "bluetooth_loader.h"
#include "bt_print_utils.h"
#include "label_printer_settings.h"

#include <cerrno>

#include "../catch_amalgamated.hpp"

namespace {

// Scoped swap of the global loader's sdp_find_rfcomm_channel pointer.
struct LoaderMock {
    helix_bt_sdp_find_rfcomm_channel_fn saved_sdp;
    LoaderMock() {
        auto& l = helix::bluetooth::BluetoothLoader::instance();
        saved_sdp = l.sdp_find_rfcomm_channel;
    }
    ~LoaderMock() {
        auto& l = helix::bluetooth::BluetoothLoader::instance();
        l.sdp_find_rfcomm_channel = saved_sdp;
    }
};

// Script + counters for the fake SDP function.
static int g_sdp_calls = 0;
static int g_sdp_next_result = 0; // 0 = success, negative = failure
static int g_sdp_next_channel = 5;

extern "C" int fake_sdp(helix_bt_context*, const char*, uint16_t, int* out) {
    g_sdp_calls++;
    if (g_sdp_next_result == 0) {
        *out = g_sdp_next_channel;
        return 0;
    }
    return g_sdp_next_result;
}

void reset_fake() {
    g_sdp_calls = 0;
    g_sdp_next_result = 0;
    g_sdp_next_channel = 5;
}

// RAII: ensure the bt_channel cache is zeroed even if a REQUIRE throws mid-test,
// so leftover state cannot leak into subsequent tests.
struct SettingsChannelResetter {
    SettingsChannelResetter() {
        helix::LabelPrinterSettingsManager::instance().init_subjects();
        helix::LabelPrinterSettingsManager::instance().set_bt_channel(0);
        reset_fake();
    }
    ~SettingsChannelResetter() {
        helix::LabelPrinterSettingsManager::instance().set_bt_channel(0);
        reset_fake();
    }
};

} // namespace

TEST_CASE("resolve_label_printer_channel: cache, then SDP, then the fallback", "[bt][resolver]") {
    enum class Sdp { ANSWERS, FAILS, MISSING };
    struct Row {
        const char* name;
        int cached;
        Sdp sdp;
        int sdp_channel;
        int fallback;
        int returned, cached_after, sdp_calls;
    };
    const Row row = GENERATE(Row{"empty cache asks SDP and caches", 0, Sdp::ANSWERS, 7, 1, 7, 7, 1},
                             Row{"a cached channel skips SDP", 9, Sdp::ANSWERS, 7, 1, 9, 9, 0},
                             Row{"SDP failure", 0, Sdp::FAILS, 0, 3, 3, 0, 1},
                             Row{"SDP failure, no fallback", 0, Sdp::FAILS, 0, 0, -1, 0, 1},
                             Row{"out-of-range SDP answer", 0, Sdp::ANSWERS, 99, 1, 1, 0, 1},
                             // The plugin is missing or the symbol did not resolve.
                             Row{"no SDP function", 0, Sdp::MISSING, 0, 4, 4, 0, 0},
                             Row{"no SDP function, no fallback", 0, Sdp::MISSING, 0, 0, -1, 0, 0});
    INFO(row.name);
    LVGLTestFixture fixture;
    LoaderMock mock;
    SettingsChannelResetter reset;
    auto& settings = helix::LabelPrinterSettingsManager::instance();
    helix::bluetooth::BluetoothLoader::instance().sdp_find_rfcomm_channel =
        row.sdp == Sdp::MISSING ? nullptr : &fake_sdp;
    if (row.cached > 0) {
        settings.set_bt_channel(row.cached);
    }
    g_sdp_next_result = row.sdp == Sdp::FAILS ? -ENOENT : 0;
    g_sdp_next_channel = row.sdp_channel;

    CHECK(helix::label::resolve_label_printer_channel("AA:BB:CC:DD:EE:FF", row.fallback) ==
          row.returned);
    CHECK(g_sdp_calls == row.sdp_calls);
    CHECK(settings.get_bt_channel() == row.cached_after);
}
