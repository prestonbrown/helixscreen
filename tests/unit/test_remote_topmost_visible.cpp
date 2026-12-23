// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which widget `helix-screen ctl <verb> <name>` lands on: the name walk (what it sees
// and where an unscoped search looks) and the pick among several matches (layer, then
// top-level ancestor index, then discovery order).

#include "../lvgl_test_fixture.h"
#include "widget_resolution.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Deletes exactly what the test parented onto the top layer, and nothing else.
/// LVGLTestFixture hands out a fresh screen per test but lv_layer_top() is
/// process-wide, so a leftover modal there sits above every later test's UI.
/// Cleaning the whole layer is not an option: safe_delete_deferred_raw()
/// reparents condemned subtrees there while their deletion is pending, so a
/// blanket clean would eat another test's in-flight teardown.
class TopLayerObjects {
  public:
    lv_obj_t* add(lv_obj_t* o) {
        owned_.push_back(o);
        return o;
    }
    ~TopLayerObjects() {
        for (lv_obj_t* o : owned_) {
            lv_obj_delete(o);
        }
    }

  private:
    std::vector<lv_obj_t*> owned_;
};

auto named(const std::string& wanted) {
    return [wanted](const char* name) { return wanted == name; };
}

lv_obj_t* named_child(lv_obj_t* parent, const char* name) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_name(o, name);
    return o;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ctl layer: the top layer is frontmost only when it takes part",
                 "[remote][ctl][pick]") {
    TopLayerObjects top_layer;
    lv_obj_t* screen_child = lv_obj_create(lv_screen_active());

    // The toast stack's shape once its last toast has gone: visible, taking no input,
    // holding nothing.
    lv_obj_t* stack = top_layer.add(lv_obj_create(lv_layer_top()));
    lv_obj_set_clickable(stack, false);
    CHECK(helix::topmost_layer_root() == screen_child);

    lv_obj_create(stack); // holding a toast
    CHECK(helix::topmost_layer_root() == stack);

    // An empty modal backdrop that takes clicks.
    lv_obj_t* backdrop = top_layer.add(lv_obj_create(lv_layer_top()));
    lv_obj_set_clickable(backdrop, true);
    CHECK(helix::topmost_layer_root() == backdrop);
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl search: hidden subtrees and the root itself are left out",
                 "[remote][ctl][search]") {
    lv_obj_t* root = named_child(lv_screen_active(), "target");
    lv_obj_t* shown = named_child(root, "target");
    lv_obj_t* hidden_parent = named_child(root, "wrapper");
    lv_obj_set_hidden(hidden_parent, true);
    lv_obj_t* inside_hidden = named_child(hidden_parent, "target");
    lv_obj_t* hidden_self = named_child(root, "target");
    lv_obj_set_hidden(hidden_self, true);

    std::vector<lv_obj_t*> visible;
    helix::collect_widgets(root, named("target"), visible);
    CHECK(visible == std::vector<lv_obj_t*>{shown});

    std::vector<lv_obj_t*> everything;
    helix::collect_widgets(root, named("target"), everything, /*include_hidden=*/true);
    CHECK(everything == std::vector<lv_obj_t*>{shown, inside_hidden, hidden_self});

    // An unnamed widget matches on the name LVGL crafts for it.
    lv_obj_t* anonymous = lv_obj_create(root);
    char crafted[128];
    lv_obj_get_name_resolved(anonymous, crafted, sizeof(crafted));
    REQUIRE(crafted[0] != '\0');
    std::vector<lv_obj_t*> found;
    helix::collect_widgets(root, named(crafted), found);
    CHECK(found == std::vector<lv_obj_t*>{anonymous});
}

TEST_CASE_METHOD(LVGLTestFixture, "ctl search: unscoped covers the screen then the top layer",
                 "[remote][ctl][search]") {
    TopLayerObjects top_layer;
    lv_obj_t* scope = lv_obj_create(lv_screen_active());
    lv_obj_t* inside = named_child(scope, "dual_target");
    lv_obj_t* in_modal = top_layer.add(named_child(lv_layer_top(), "dual_target"));

    // Screen first: the order is the discovery order topmost_visible() ties on.
    CHECK(helix::search_widgets(nullptr, named("dual_target")) ==
          std::vector<lv_obj_t*>{inside, in_modal});
    CHECK(helix::search_widgets(scope, named("dual_target")) == std::vector<lv_obj_t*>{inside});
}
