#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# helix-verify-pins.sh: the pin table install.sh carries, from built helix-verify binaries.
#
#   scripts/helix-verify-pins.sh DIR > pins.txt
#
# DIR holds one helix-verify-<platform>/helix-verify per release platform, the layout the
# release workflow's build-verify artifacts download into. Prints "<platform> <sha256>" per
# binary, sorted by platform, for bundle-installer.sh (HELIX_VERIFY_PINS) and for the R2
# upload path verify/<platform>/<sha256>/helix-verify. Fails when DIR holds none.

set -eu

dir=${1:?usage: helix-verify-pins.sh DIR}
pins=""
for bin in "$dir"/helix-verify-*/helix-verify; do
    [ -f "$bin" ] || continue
    plat=$(basename "$(dirname "$bin")")
    plat=${plat#helix-verify-}
    sha=$(sha256sum "$bin" | awk '{print $1}')
    pins="${pins}${plat} ${sha}
"
done
if [ -z "$pins" ]; then
    echo "helix-verify-pins.sh: no helix-verify-<platform>/helix-verify under $dir" >&2
    exit 1
fi
printf '%s' "$pins" | LC_ALL=C sort
