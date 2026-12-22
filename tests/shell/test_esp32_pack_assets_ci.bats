#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Pins the one job that can actually run the ESP32 packed-asset round-trip.
#
# tests/python/test_esp32_pack_assets.py drives the real mkfrogfs.py out of
# managed_components/jkent__frogfs -- a gitignored tree with zero tracked files
# that only exists after `idf.py reconfigure`. Every other CI job is a plain
# checkout with no ESP-IDF, so the module can only skip there, and a skip means
# every assertion in it is silently discarded.
#
# The hard-fail is keyed on HELIX_FROGFS_REQUIRED, not $CI: the nightly Python
# job cannot close that gap. The coverage lives in esp32-build.yml,
# which vendors the component as a side effect of packing the storage image and
# runs the module with HELIX_FROGFS_REQUIRED=1. That is a two-part contract --
# the workflow sets the variable, the module fails on it -- and nothing else
# reads either half, so silently dropping one end restores exactly the
# green-forever hole the module was written to prevent. Both ends are pinned
# here.

# Overridable so these gates can be proven to FIRE against hand-broken copies.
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
