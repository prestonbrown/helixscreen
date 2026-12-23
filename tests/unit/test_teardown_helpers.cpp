// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_container_delete_net.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/process_async_timers.h"

#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

// Tests for the safe-deletion helpers

using namespace helix::ui;

// safe_delete_deferred() tests

// safe_delete_subtree() tests (#983 teardown-time grid safety)

/// Build a grid container with @p n children laid out in a single column.
/// The grid descriptors are static so they outlive the layout pass.
static lv_obj_t* make_grid_with_children(lv_obj_t* parent, int n,
                                         std::vector<lv_obj_t*>& out_children) {
    static int32_t col_dsc[] = {LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    static int32_t row_dsc[16];
    for (int i = 0; i < n && i < 15; ++i)
        row_dsc[i] = 40;
    row_dsc[n < 15 ? n : 15] = LV_GRID_TEMPLATE_LAST;

    lv_obj_t* grid = lv_obj_create(parent);
    lv_obj_set_size(grid, 200, 200);
    lv_obj_set_layout(grid, LV_LAYOUT_GRID);
    lv_obj_set_grid_dsc_array(grid, col_dsc, row_dsc);

    out_children.clear();
    for (int i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_create(grid);
        lv_obj_set_grid_cell(child, LV_GRID_ALIGN_STRETCH, 0, 1, LV_GRID_ALIGN_STRETCH, i, 1);
        out_children.push_back(child);
    }
    lv_obj_update_layout(grid);
    return grid;
}

/// Returns true if @p needle is currently a direct child of @p container.
static bool is_child_of(lv_obj_t* container, lv_obj_t* needle) {
    uint32_t count = lv_obj_get_child_count(container);
    for (uint32_t i = 0; i < count; ++i) {
        if (lv_obj_get_child(container, static_cast<int32_t>(i)) == needle)
            return true;
    }
    return false;
}

// Detach is SYNCHRONOUS into an off-tree, layout-less condemned
// container, the structural guarantee that distinguishes safe_delete_subtree
// from a plain safe_delete_deferred. Both helpers drop the child out of the
// grid synchronously (deferred reparents to lv_layer_top()), so a bare
// child-count assertion does NOT distinguish them. The distinguishing property
// is the NEW parent: safe_delete_subtree moves the child into a hidden, size-0,
// non-scrollable, layout-less condemned container, NOT lv_layer_top() (a
// real, full-screen, layout-capable layer). The parent-property assertions
// below FAIL for safe_delete_deferred, proving this test exercises the stronger
// behavior.
TEST_CASE_METHOD(LVGLTestFixture,
                 "safe_delete_subtree detaches child into off-tree condemned container",
                 "[cleanup][cleanup_helpers][grid]") {
    constexpr int N = 4;
    std::vector<lv_obj_t*> children;
    lv_obj_t* grid = make_grid_with_children(test_screen(), N, children);
    REQUIRE(lv_obj_get_child_count(grid) == N);

    lv_obj_t* victim = children[1];
    REQUIRE(is_child_of(grid, victim));

    helix::ui::safe_delete_subtree(victim);

    // Immediately, BEFORE any async drain, the grid no longer lists the child.
    REQUIRE(lv_obj_get_child_count(grid) == N - 1);
    REQUIRE_FALSE(is_child_of(grid, victim));

    // The child's NEW parent is the condemned container, not lv_layer_top().
    // (safe_delete_deferred would put it on lv_layer_top(), failing these.)
    lv_obj_t* new_parent = lv_obj_get_parent(victim);
    REQUIRE(new_parent != nullptr);
    REQUIRE(new_parent != lv_layer_top());
    REQUIRE(new_parent != grid);
    // The condemned container is hidden, size-0, and non-scrollable.
    REQUIRE(lv_obj_is_hidden(new_parent));
    REQUIRE_FALSE(lv_obj_is_scrollable(new_parent));
    REQUIRE(lv_obj_get_width(new_parent) == 0);
    REQUIRE(lv_obj_get_height(new_parent) == 0);

    // A relayout before and after the deferred free never iterates the detached child.
    REQUIRE_NOTHROW(lv_obj_update_layout(grid));
    REQUIRE(lv_obj_get_child_count(grid) == N - 1);
    process_async_timers();
    REQUIRE_NOTHROW(lv_obj_update_layout(grid));
}

// The base destructor disarms the net: a derived view that forgets to detach would
// otherwise leave the container calling into a half-destroyed object.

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
