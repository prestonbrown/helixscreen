#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Only esp32-build.yml has the vendored frogfs component, so only there can
# tests/python/test_esp32_pack_assets.py run; HELIX_FROGFS_REQUIRED makes it
# fail instead of skip. Both ends of that contract are checked.

YML="${HELIX_TEST_ESP32_YML:-.github/workflows/esp32-build.yml}"
MODULE="${HELIX_TEST_PACK_MODULE:-tests/python/test_esp32_pack_assets.py}"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "esp32-build runs the packed-asset module with the variable that makes it fail, not skip" {
    # Comments name these too, so only uncommented YAML counts.
    local yml
    yml=$(grep -vE '^[[:space:]]*#' "$YML")
    contains "pytest tests/python/test_esp32_pack_assets.py" "$yml"
    contains "HELIX_FROGFS_REQUIRED" "$yml"
    grep -q 'os.environ.get("HELIX_FROGFS_REQUIRED")' "$MODULE"
}
