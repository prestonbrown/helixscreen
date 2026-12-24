// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bed_mesh_renderer.h"

#include "../catch_amalgamated.hpp"

using Catch::Approx;

#if HELIX_HAS_BED_MESH_3D
namespace {
constexpr int W = 600;
constexpr int H = 400;

} // namespace

TEST_CASE("bed mesh renderer: set_bounds and set_render_mode reset zoom and pan",
          "[bed_mesh][zoom]") {
    bed_mesh_renderer_t* r = bed_mesh_renderer_create();
    REQUIRE(r != nullptr);

    bed_mesh_renderer_apply_two_finger(r, 0.0, 0.0, 3.0, 100.0, 100.0, W, H);
    bed_mesh_renderer_apply_two_finger(r, 20.0, 10.0, 1.0, 100.0, 100.0, W, H);
    REQUIRE(bed_mesh_renderer_get_view_state(r)->zoom == Approx(3.0));
    REQUIRE(bed_mesh_renderer_get_view_state(r)->pan_x != 0.0);

    bed_mesh_renderer_set_bounds(r, 0, 235, 0, 235, 10, 225, 10, 225);
    CHECK(bed_mesh_renderer_get_view_state(r)->zoom == 1.0);
    CHECK(bed_mesh_renderer_get_view_state(r)->pan_x == 0.0);
    CHECK(bed_mesh_renderer_get_view_state(r)->pan_y == 0.0);

    bed_mesh_renderer_apply_two_finger(r, 0.0, 0.0, 2.0, 100.0, 100.0, W, H);
    bed_mesh_renderer_set_render_mode(r, helix::BedMeshRenderMode::Force3D);
    CHECK(bed_mesh_renderer_get_view_state(r)->zoom == 1.0);

    bed_mesh_renderer_destroy(r);
}
#endif
