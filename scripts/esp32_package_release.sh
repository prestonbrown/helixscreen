#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# esp32_package_release.sh - Bundle a built K-Touch firmware into the release zip.
#
# Usage: esp32_package_release.sh TAG [BUILD_DIR] [OUT_DIR]
#
#   TAG        Release tag, e.g. v1.1.0-beta.4 (names the zip)
#   BUILD_DIR  ESP-IDF build directory (default firmware/helixscreen-esp32/build)
#   OUT_DIR    Where the zip lands (default releases)
#
# Writes OUT_DIR/helixscreen-esp32-ktouch-TAG.zip holding one folder with:
#   helixscreen-esp32-ktouch-factory.bin  every image merged, flashed at 0x0
#   flash_args + the images it names      for an update that keeps WiFi; the recovery
#                                         app (recovery/) is one of them
#   README.txt                            both esptool commands
#   licenses/                             the license files every package carries
#   helixscreen-esp32-ktouch-logtok.json  the token database that turns this build's
#                                         console log into text (detokenize_log.py)
# and, beside the zip, the two images an over-the-air update fetches, which
# generate-manifest.sh lists under the esp32-ktouch key:
#   OUT_DIR/helixscreen-esp32-ktouch-main-TAG.bin     the app image for the single app slot
#                                                     the recovery app installs into
#   OUT_DIR/helixscreen-esp32-ktouch-storage-TAG.bin  the packed asset image it was built with
#
# Needs esptool importable by $PYTHON (default python3): the ESP-IDF image's
# python has it. Called by .github/workflows/esp32-build.yml when releasing.

set -euo pipefail

TAG="${1:?usage: esp32_package_release.sh TAG [BUILD_DIR] [OUT_DIR]}"
BUILD_DIR="${2:-firmware/helixscreen-esp32/build}"
OUT_DIR="${3:-releases}"
PYTHON="${PYTHON:-python3}"

NAME="helixscreen-esp32-ktouch-${TAG}"
FACTORY="helixscreen-esp32-ktouch-factory.bin"
LOGTOK="helixscreen-esp32-ktouch-logtok.json"
PARTITIONS="$BUILD_DIR/../partitions.csv"

[ -f "$BUILD_DIR/flash_args" ] || { echo "error: no flash_args in $BUILD_DIR (build first)" >&2; exit 1; }
# Without its database a release's console log cannot be read at all.
[ -f "$BUILD_DIR/helixscreen_esp32.logtok.json" ] ||
    { echo "error: no helixscreen_esp32.logtok.json in $BUILD_DIR (build first)" >&2; exit 1; }
python3 -c 'import json, sys; sys.exit(0 if json.load(open(sys.argv[1])).get("tokens") else 1)' \
    "$BUILD_DIR/helixscreen_esp32.logtok.json" ||
    { echo "error: $BUILD_DIR/helixscreen_esp32.logtok.json has no tokens (built with CONFIG_HELIX_LOG_TOKENIZE off?)" >&2; exit 1; }
# A release's image must be a release build, or a board on it that loses its assets would never
# fetch them. A tag other than VERSION.txt's (a dry run's) is no release of this tree.
VERSION_FILE="$(cd "$(dirname "$0")/.." && pwd)/VERSION.txt"
if [ -f "$VERSION_FILE" ] && [ "$TAG" = "v$(head -n1 "$VERSION_FILE" | tr -d '[:space:]')" ] &&
    [ "$(cat "$BUILD_DIR/helix_release_build" 2>/dev/null)" != 1 ]; then
    echo "error: $TAG is this tree's version but $BUILD_DIR was not built as a release (helix_release_build)" >&2
    exit 1
fi
# Two images at one offset: one silently replaces the other on the board.
dup_offset=$(tail -n +2 "$BUILD_DIR/flash_args" | awk 'NF { print $1 }' | sort | uniq -d | head -n1)
[ -z "$dup_offset" ] ||
    { echo "error: $BUILD_DIR/flash_args writes two images at $dup_offset" >&2; exit 1; }
# The images the 1.2 layout depends on, each at its own partition: the recovery app in `factory`
# (the board installs every update through it), the HelixScreen app in ota_0 (the IDF default
# writes the app at `factory`), and a blank otadata, so the first start after the flash boots
# recovery rather than a slot an older layout selected. Prints the image's path.
partition_offset() {
    awk -F, -v n="$1" '{ gsub(/ /, "") } $1 == n { print $4 }' "$PARTITIONS"
}
require_image() {
    local part="$1" want="$2" what="$3" off img
    off=$(partition_offset "$part")
    [ -n "$off" ] || { echo "error: no $part partition in $PARTITIONS" >&2; return 1; }
    img=$(awk -v off="$off" 'NR > 1 && $1 == off { print $2 }' "$BUILD_DIR/flash_args")
    if [ -z "$img" ] || [ ! -s "$BUILD_DIR/$img" ] || { [ -n "$want" ] && [ "$img" != "$want" ]; }; then
        echo "error: $BUILD_DIR/flash_args writes no $what at $part ($off)" >&2
        return 1
    fi
    printf '%s\n' "$img"
}
recovery_image=$(require_image factory "" "recovery app (build firmware/helixscreen-recovery first)") || exit 1
require_image ota_0 helixscreen_esp32.bin "HelixScreen app (helixscreen_esp32.bin)" >/dev/null || exit 1
require_image otadata ota_data_initial.bin "blank otadata (ota_data_initial.bin)" >/dev/null || exit 1
# The storage image published beside the app must be the one the app checks itself against.
"$(dirname "$0")/esp32_check_asset_hash.sh" "$BUILD_DIR"

mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
PKG="$STAGE/$NAME"
mkdir -p "$PKG"

# flash_args: an options line, then "<offset> <relative path>" per image.
cp "$BUILD_DIR/flash_args" "$PKG/"
tail -n +2 "$BUILD_DIR/flash_args" | while read -r _offset path; do
    [ -n "$path" ] || continue
    mkdir -p "$PKG/$(dirname "$path")"
    cp "$BUILD_DIR/$path" "$PKG/$path"
done

cp "$BUILD_DIR/helixscreen_esp32.logtok.json" "$PKG/$LOGTOK"

SRC_DIR="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$PKG/licenses"
cp "$SRC_DIR/LICENSE" "$SRC_DIR/LICENSE-EXCEPTIONS.md" "$SRC_DIR/COPYRIGHT" "$PKG/licenses/"
python3 "$SRC_DIR/scripts/third_party_notices.py" write "$PKG/licenses/THIRD-PARTY-NOTICES.txt"

# No --fill-flash-size: the image must stop short of the cfg partition, so a
# fresh install leaves saved settings alone.
(cd "$PKG" && "$PYTHON" -m esptool --chip esp32s3 merge_bin -o "$FACTORY" @flash_args)

cfg_offset=$(partition_offset cfg)
[ -n "$cfg_offset" ] || { echo "error: no cfg partition in $PARTITIONS" >&2; exit 1; }
size=$(wc -c < "$PKG/$FACTORY" | tr -d ' ')
if [ "$size" -gt $((cfg_offset)) ]; then
    printf 'error: %s is %d bytes and would overwrite cfg at %s\n' "$FACTORY" "$size" "$cfg_offset" >&2
    exit 1
fi

cat > "$PKG/README.txt" <<EOF
HelixScreen ${TAG} for the BigTreeTech K-Touch (ESP32-S3) - ALPHA

Install esptool once:   pipx install esptool  (or pip install esptool in a virtualenv)
Connect the K-Touch by USB-C. Its port is /dev/ttyUSB0 on Linux,
/dev/cu.usbserial-* or /dev/cu.wchusbserial* on macOS, COMx on Windows (CH340 driver).
Run the commands from inside this folder. If a write fails, retry with -b 115200.

Fresh install (also wipes saved WiFi; settings are kept):
  python3 -m esptool --chip esp32s3 -p PORT -b 460800 write_flash 0x0 ${FACTORY}
After it the screen opens WiFi setup: join the HelixScreen-XXXX network from a
phone and choose your WiFi.

Update an existing HelixScreen install (keeps WiFi and settings):
  python3 -m esptool --chip esp32s3 -p PORT -b 460800 write_flash @flash_args
This also moves a screen from HelixScreen 1.1 to the 1.2 flash layout, whose
recovery app installs later updates over WiFi.

The serial console prints most log lines as "$..." records. To read a capture:
  python3 scripts/detokenize_log.py ${LOGTOK} serial.log
(scripts/detokenize_log.py is in the HelixScreen source tree.)

Full guide: https://github.com/prestonbrown/helixscreen/blob/main/docs/user/INSTALL.md
EOF

rm -f "$OUT_DIR/$NAME.zip"
(cd "$STAGE" && zip -qr "$OUT_DIR/$NAME.zip" "$NAME")
cp "$BUILD_DIR/helixscreen_esp32.bin" "$OUT_DIR/helixscreen-esp32-ktouch-main-${TAG}.bin"
cp "$BUILD_DIR/storage_frogfs.bin" "$OUT_DIR/helixscreen-esp32-ktouch-storage-${TAG}.bin"
echo "Packaged $OUT_DIR/$NAME.zip ($FACTORY: $size bytes, cfg at $cfg_offset; recovery app $recovery_image) and its main and storage images"
