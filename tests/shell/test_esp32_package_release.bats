#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/esp32_package_release.sh against a fake build directory. A fake
# python stands in for esptool's merge_bin and writes an image of
# $FAKE_FACTORY_BYTES, so the cfg-overlap guard can be driven both ways
# without ESP-IDF.

load helpers

SCRIPT="scripts/esp32_package_release.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FW="$BATS_TEST_TMPDIR/fw"
    BUILD="$FW/build"
    OUT="$BATS_TEST_TMPDIR/out"
    mkdir -p "$BUILD/bootloader" "$BUILD/partition_table" "$BUILD/recovery"
    printf -- '--flash_mode dout --flash_freq 80m --flash_size 16MB\n0x0 bootloader/bootloader.bin\n0x1a0000 helixscreen_esp32.bin\n0x8000 partition_table/partition-table.bin\n0xf000 ota_data_initial.bin\n0x20000 recovery/helixscreen_recovery.bin\n' \
        > "$BUILD/flash_args"
    echo recovery > "$BUILD/recovery/helixscreen_recovery.bin"
    echo boot > "$BUILD/bootloader/bootloader.bin"
    echo blank > "$BUILD/ota_data_initial.bin"
    echo ota-storage > "$BUILD/storage_frogfs.bin"
    # The app image carries the hash of the storage image it was built with.
    printf 'ota-app\0%s\0' "$(sha256sum "$BUILD/storage_frogfs.bin" | cut -d' ' -f1)" \
        > "$BUILD/helixscreen_esp32.bin"
    echo table > "$BUILD/partition_table/partition-table.bin"
    echo '{"format": 1, "tokens": {"0": "boot {}"}}' > "$BUILD/helixscreen_esp32.logtok.json"
    printf 'nvs,      data, nvs,     0x9000,   0x6000,\notadata,  data, ota,     0xf000,   0x2000,\nfactory,  app,  factory, 0x20000,  0x180000,\nota_0,    app,  ota_0,   0x1a0000, 0xb80000,\ncfg,      data, spiffs,  0x1000,   0x20000,\n' \
        > "$FW/partitions.csv"

    FAKE_PY="$BATS_TEST_TMPDIR/fakepy"
    cat > "$FAKE_PY" <<'EOF'
#!/usr/bin/env bash
# Mimics `python -m esptool ... merge_bin -o FILE @flash_args`.
while [ $# -gt 0 ]; do
    if [ "$1" = "-o" ]; then head -c "$FAKE_FACTORY_BYTES" /dev/zero > "$2"; exit 0; fi
    shift
done
exit 1
EOF
    chmod +x "$FAKE_PY"
}

@test "the zip holds the factory image, flash_args, every image it names and a README" {
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -eq 0 ] || fail "$output"

    run unzip -Z1 "$OUT/helixscreen-esp32-ktouch-v1.2.3.zip"
    [ "$status" -eq 0 ] || fail "$output"
    local d=helixscreen-esp32-ktouch-v1.2.3 f
    for f in helixscreen-esp32-ktouch-factory.bin flash_args README.txt helixscreen_esp32.bin ota_data_initial.bin \
             recovery/helixscreen_recovery.bin bootloader/bootloader.bin partition_table/partition-table.bin \
             helixscreen-esp32-ktouch-logtok.json; do
        grep -qx "$d/$f" <<<"$output" || fail "missing $d/$f in:"$'\n'"$output"
    done

    run unzip -p "$OUT/helixscreen-esp32-ktouch-v1.2.3.zip" "$d/README.txt"
    [[ "$output" == *"write_flash 0x0 helixscreen-esp32-ktouch-factory.bin"* ]] || fail "$output"
    [[ "$output" == *"write_flash @flash_args"* ]] || fail "$output"
    [[ "$output" == *"detokenize_log.py helixscreen-esp32-ktouch-logtok.json"* ]] || fail "$output"
}

@test "the main and storage images are published beside the zip under the release's names" {
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -eq 0 ] || fail "$output"
    cmp "$BUILD/helixscreen_esp32.bin" "$OUT/helixscreen-esp32-ktouch-main-v1.2.3.bin" ||
        fail "main image not published"
    cmp "$BUILD/storage_frogfs.bin" "$OUT/helixscreen-esp32-ktouch-storage-v1.2.3.bin" ||
        fail "storage image not published"
}

@test "this tree's own release tag packages only a release build" {
    local tag
    tag="v$(head -n1 VERSION.txt | tr -d '[:space:]')"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" "$tag" "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged a build with no release marker: $output"
    [[ "$output" == *"not built as a release"* ]] || fail "$output"

    echo 0 > "$BUILD/helix_release_build"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" "$tag" "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged a dev build as $tag: $output"

    echo 1 > "$BUILD/helix_release_build"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" "$tag" "$BUILD" "$OUT"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a storage image other than the one the app was built with is refused" {
    echo repacked-storage > "$BUILD/storage_frogfs.bin"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged assets the app does not match: $output"
    [[ "$output" == *"was not built with storage_frogfs.bin"* ]] || fail "$output"
    [ ! -e "$OUT/helixscreen-esp32-ktouch-storage-v1.2.3.bin" ] || fail "storage image published anyway"
}

@test "a flash set without the recovery app is refused" {
    sed -i '/recovery/d' "$BUILD/flash_args"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged a release with no recovery app: $output"
    [[ "$output" == *"no recovery app"* ]] || fail "$output"
    [ ! -e "$OUT/helixscreen-esp32-ktouch-v1.2.3.zip" ] || fail "zip written anyway"
}

@test "a flash set with two images at one offset is refused" {
    echo '0x20000 helixscreen_esp32.bin' >> "$BUILD/flash_args"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged two images at one offset: $output"
    [[ "$output" == *"two images at 0x20000"* ]] || fail "$output"
}

@test "a flash set without the app at ota_0 is refused" {
    sed -i 's/^0x1a0000 helixscreen_esp32.bin$/0x110000 helixscreen_esp32.bin/' "$BUILD/flash_args"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged an app outside ota_0: $output"
    [[ "$output" == *"no HelixScreen app"*"ota_0 (0x1a0000)"* ]] || fail "$output"
    [ ! -e "$OUT/helixscreen-esp32-ktouch-v1.2.3.zip" ] || fail "zip written anyway"
}

@test "a flash set that leaves otadata as it was is refused" {
    sed -i '/ota_data_initial/d' "$BUILD/flash_args"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged a set with no blank otadata: $output"
    [[ "$output" == *"no blank otadata"* ]] || fail "$output"
    [ ! -e "$OUT/helixscreen-esp32-ktouch-v1.2.3.zip" ] || fail "zip written anyway"
}

@test "a build without its token database is refused" {
    rm "$BUILD/helixscreen_esp32.logtok.json"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged a build with no token database: $output"
    [[ "$output" == *"logtok.json"* ]] || fail "$output"
}

@test "a build whose token database is empty is refused" {
    echo '{"format": 1, "tokens": {}}' > "$BUILD/helixscreen_esp32.logtok.json"
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4096 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "packaged an empty token database: $output"
    [[ "$output" == *"no tokens"* ]] || fail "$output"
}

@test "a factory image reaching the cfg partition is refused" {
    # cfg sits at 0x1000 in the fixture table: one byte past it must fail.
    PYTHON="$FAKE_PY" FAKE_FACTORY_BYTES=4097 run bash "$SCRIPT" v1.2.3 "$BUILD" "$OUT"
    [ "$status" -ne 0 ] || fail "accepted an image that overwrites cfg: $output"
    [[ "$output" == *"would overwrite cfg"* ]] || fail "$output"
    [ ! -e "$OUT/helixscreen-esp32-ktouch-v1.2.3.zip" ] || fail "zip written anyway"
}
