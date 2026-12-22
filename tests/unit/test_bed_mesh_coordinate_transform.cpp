// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bed_mesh_coordinate_transform.h"

#include "../catch_amalgamated.hpp"

using namespace helix::mesh;
using Catch::Approx;

// mesh_col_to_world_x() Tests

TEST_CASE("Bed Mesh Transform: mesh_col_to_world_x - edge cases",
          "[calibration][transform][edge]") {
    SECTION("Single column mesh") {
        double x = mesh_col_to_world_x(0, 1, 10.0);
        REQUIRE(x == Approx(0.0));
    }

    SECTION("Even number of columns") {
        // 4 columns: center is between column 1 and 2
        double x0 = mesh_col_to_world_x(0, 4, 10.0);
        double x1 = mesh_col_to_world_x(1, 4, 10.0);
        double x2 = mesh_col_to_world_x(2, 4, 10.0);
        double x3 = mesh_col_to_world_x(3, 4, 10.0);

        REQUIRE(x0 == Approx(-15.0));
        REQUIRE(x1 == Approx(-5.0));
        REQUIRE(x2 == Approx(5.0));
        REQUIRE(x3 == Approx(15.0));
    }
}

// mesh_row_to_world_y() Tests

TEST_CASE("Bed Mesh Transform: mesh_row_to_world_y - bottom rows (inverted)",
          "[calibration][transform]") {
    SECTION("3x3 mesh, bottom row (row 2)") {
        // Bottom row in mesh -> negative Y in world (inverted)
        double y = mesh_row_to_world_y(2, 3, 10.0);
        REQUIRE(y == Approx(-10.0));
    }

    SECTION("5x5 mesh, bottom row (row 4)") {
        double y = mesh_row_to_world_y(4, 5, 10.0);
        REQUIRE(y == Approx(-20.0));
    }

    SECTION("5x5 mesh, second from bottom") {
        double y = mesh_row_to_world_y(3, 5, 10.0);
        REQUIRE(y == Approx(-10.0));
    }
}

// mesh_z_to_world_z() Tests

TEST_CASE("Bed Mesh Transform: mesh_z_to_world_z - different scales", "[calibration][transform]") {
    SECTION("Scale 10.0 - amplify variations") {
        double z = mesh_z_to_world_z(0.6, 0.5, 10.0);
        REQUIRE(z == Approx(1.0)); // 0.1 * 10.0
    }

    SECTION("Scale 0.5 - reduce variations") {
        double z = mesh_z_to_world_z(0.6, 0.5, 0.5);
        REQUIRE(z == Approx(0.05)); // 0.1 * 0.5
    }

    SECTION("Scale 100.0 - extreme amplification") {
        double z = mesh_z_to_world_z(0.51, 0.5, 100.0);
        REQUIRE(z == Approx(1.0)); // 0.01 * 100.0
    }
}

// Integration Tests - Complete Mesh Transformation
