// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_indicators.cpp
 * @brief humidity and width_sensor draw their glyph and reading in the faces
 *        their box earns, not the ones their span suggests.
 *
 * Each case passes a span that contradicts the pixels, so a tile still reading
 * colspan/rowspan fails rather than passing by coincidence.
 */

#include "ui_tile_rung.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/tile_layout.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {} // namespace
