// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The base destructor disarms the net: a derived view that forgets to detach would
// otherwise leave the container calling into a half-destroyed object.

#include "ui_container_delete_net.h"

#include "../lvgl_test_fixture.h"

#include <memory>

#include "../catch_amalgamated.hpp"

namespace {

/// A view whose destructor does not detach the net.
class ForgetfulNetView : public ContainerDeleteNet {
  public:
    using ContainerDeleteNet::netted_container;
    using ContainerDeleteNet::retarget_container_net;

    int destroyed_calls = 0;

  protected:
    void on_netted_container_destroyed() override {
        destroyed_calls++;
    }
};

/// Is the net still armed on @p obj for @p view? Read from LVGL's event list, since
/// firing it would be the use-after-free under test.
bool net_installed(lv_obj_t* obj, const void* view) {
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc != nullptr && lv_event_dsc_get_user_data(dsc) == view) {
            return true;
        }
    }
    return false;
}

} // namespace

// A view member can be destroyed while its container is still alive and only
// deleted afterwards (StaticPanelRegistry::destroy_all() runs before lv_deinit()).
TEST_CASE_METHOD(LVGLTestFixture, "ContainerDeleteNet detaches in its own destructor",
                 "[container_delete_net][teardown][uaf]") {
    // A live owner is told its container went (#1396).
    lv_obj_t* doomed = lv_obj_create(test_screen());
    auto view = std::make_unique<ForgetfulNetView>();
    view->retarget_container_net(doomed);
    REQUIRE(view->netted_container() == doomed);
    lv_obj_delete(doomed);
    CHECK(view->destroyed_calls == 1);
    CHECK(view->netted_container() == nullptr);

    lv_obj_t* container = lv_obj_create(test_screen());
    view->retarget_container_net(container);
    REQUIRE(net_installed(container, view.get()));

    const void* dead = view.get();
    view.reset();
    CHECK_FALSE(net_installed(container, dead));
    lv_obj_delete(container);
}
