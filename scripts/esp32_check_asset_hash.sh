#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# esp32_check_asset_hash.sh [BUILD_DIR]: the K-Touch app image carries the SHA-256 of the packed
# asset image beside it (HELIX_ASSET_SHA256, checked against the storage partition at boot), so
# a board flashed with the two never rejects its own assets. Exits 1 when the app was built
# with another asset image. esp32-build runs it on every build, esp32_package_release.sh before
# it publishes either image.

set -euo pipefail

BUILD_DIR="${1:-firmware/helixscreen-esp32/build}"
storage_sha=$(sha256sum "$BUILD_DIR/storage_frogfs.bin" | cut -d' ' -f1)
if ! LC_ALL=C grep -qaF "$storage_sha" "$BUILD_DIR/helixscreen_esp32.bin"; then
    echo "error: helixscreen_esp32.bin was not built with storage_frogfs.bin ($storage_sha)" >&2
    exit 1
fi
echo "helixscreen_esp32.bin carries storage_frogfs.bin's hash ($storage_sha)"
