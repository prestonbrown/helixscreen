#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_platform_manifest.py and scripts/platform_manifest.py.

load helpers

GATE="scripts/check_platform_manifest.py"
DERIVE="scripts/platform_manifest.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/manifest"
    mkdir -p "$WORK"
}

make_tree() {
    TREE="$WORK/tree"
    rm -rf "$TREE"
    mkdir -p "$TREE/mk" "$TREE/assets/config" "$TREE/scripts/lib/installer" "$TREE/src/system" "$TREE/src/diagnostics" "$TREE/src/update" "$TREE/src/settings" "$TREE/include" "$TREE/config"
    cp assets/config/platforms.json "$TREE/assets/config/"
    cp config/restore-user-config.sh "$TREE/config/"
    cp mk/cross.mk mk/images.mk "$TREE/mk/"
    cp scripts/lib/installer/common.sh scripts/lib/installer/platform.sh "$TREE/scripts/lib/installer/"
    cp src/diagnostics/log_collector.cpp src/diagnostics/debug_bundle_collector.cpp "$TREE/src/diagnostics/"
    cp src/update/update_checker.cpp "$TREE/src/update/"
    cp src/settings/helix_cache_dir.cpp "$TREE/src/settings/"
    cp include/helix_install_roots.h "$TREE/include/"
}

@test "deriver: resolution, splash classes and image size follow the effective panel" {
    local row query platform want
    # k2 is a 480x800 panel rotated to landscape; k1 and mips carry a hedge class
    # for an unmeasured board; pi's panel is only known at runtime.
    for row in "effective-resolution|k2|800x480" "effective-resolution|ad5x|800x480" \
        "splash-3d-sizes|k2|medium" "splash-3d-sizes|cc1|micro" "splash-3d-sizes|k1|medium small" \
        "splash-3d-sizes|mips|medium small" "splash-3d-sizes|pi|" "printer-image-size|k2|300"; do
        IFS='|' read -r query platform want <<< "$row"
        run python3 "$DERIVE" "$query" "$platform"
        [ "$status" -eq 0 ] && [ "$output" = "$want" ] || { echo "row $row: got $status '$output'"; return 1; }
    done
}

@test "deriver: an unknown platform fails instead of silently selecting everything" {
    run python3 "$DERIVE" splash-3d-sizes not-a-platform
    [ "$status" -ne 0 ] || fail "expected a non-zero exit, got: $output"
    contains "unknown platform" "$output"
}

@test "gate: reports a package target wired to another platform's splash classes" {
    make_tree
    sed -i 's|^package-k2: \(.*\)gen-splash-3d-k2|package-k2: \1gen-splash-3d-k1|' "$TREE/mk/cross.mk"
    run python3 "$GATE" --quiet --root "$TREE"
    contains "package-k2 depends on gen-splash-3d-k1" "$output"
}

@test "check_cache_rungs reports a manifest cache_dir the cascade lacks" {
    make_tree
    run python3 "$GATE" --quiet --root "$TREE"
    lacks "[cache-rungs]" "$output"

    python3 -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); \
d["platforms"]["k2"]["storage"]["cache_dir"]="/brand-new-mount/helixscreen-state/cache"; \
json.dump(d,open(p,"w"),indent=2)' "$TREE/assets/config/platforms.json"
    run python3 "$GATE" --quiet --root "$TREE"
    contains "[cache-rungs]" "$output"
    contains "/brand-new-mount/helixscreen-state/cache" "$output"
}

# Edit one storage field of the scratch tree's manifest: platform, key, JSON value
# (null deletes the key).
set_storage() {
    python3 -c 'import json,sys; p,pid,k,v=sys.argv[1:]; d=json.load(open(p)); \
st=d["platforms"][pid]["storage"]; v=json.loads(v); \
st.pop(k,None) if v is None else st.__setitem__(k,v); \
json.dump(d,open(p,"w"),indent=2)' "$TREE/assets/config/platforms.json" "$@"
}

@test "gate: user config inside the payload, missing, or never resolved on the device is reported" {
    make_tree
    run python3 "$GATE" --quiet --root "$TREE"
    [ "$status" -eq 0 ] || fail "the shipped manifest fails the gate: $output"
    lacks "[config-in-payload]" "$output"
    local pid key value rc want
    while IFS='|' read -r pid key value rc want; do
        make_tree
        set_storage "$pid" "$key" "$value"
        run python3 "$GATE" --quiet --root "$TREE"
        [ "$status" -ge "$rc" ] || fail "row: $pid $value: passed without --strict: $output"
        contains "$want" "$output" || { echo "row: $pid $value: $output"; return 1; }
    done <<'ROWS'
ad5x|user_config_dir|"/srv/helixscreen/config"|0|ad5x: user_config_dir /srv/helixscreen/config is inside the payload root
ad5x|user_config_dir|null|1|ad5x: no user_config_dir, so user config stays in /srv/helixscreen/config
ad5m|user_config_dir_by_firmware|{"klipper_mod": "/r/c", "zmod": "/srv/helixscreen/config", "forge_x": "/r/c"}|0|ad5m (zmod): user_config_dir /srv/helixscreen/config is inside the payload root
k1|user_config_dir|"/brand-new-mount/printer_data/config/helixscreen"|0|k1: config/restore-user-config.sh never resolves user_config_dir /brand-new-mount
k2|root|"/brand-new-mount/helixscreen"|0|HELIX_INSTALL_DIRS does not sweep /brand-new-mount/helixscreen
ROWS
}

# A staged release tree as it is before pruning.
make_stage() {
    STAGE="$WORK/stage"
    rm -rf "$STAGE"
    mkdir -p "$STAGE/assets/images/prerendered" "$STAGE/assets/images/printers/prerendered"
    for cls in micro tiny small medium large xlarge ultrawide; do
        for mode in light dark; do
            echo x > "$STAGE/assets/images/prerendered/splash-3d-$mode-$cls.bin"
            echo x > "$STAGE/assets/images/helixscreen-logo-3d-$mode.png"
        done
    done
    for cls in tiny medium large xlarge; do
        echo x > "$STAGE/assets/images/prerendered/splash-logo-$cls.bin"
    done
    for printer in creality-k2 generic-corexy voron-v2; do
        echo x > "$STAGE/assets/images/printers/$printer.png"
        for size in 150 300; do
            echo x > "$STAGE/assets/images/printers/prerendered/$printer-$size.bin"
        done
    done
}

@test "prune: keeps what the panel selects, everything for a runtime panel, and is idempotent" {
    local row platform splash gone res other before p="assets/images"
    for row in "k2|medium|micro|300|150" "cc1|micro|medium|150|300"; do
        IFS='|' read -r platform splash gone res other <<< "$row"
        make_stage
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE"
        [ "$status" -eq 0 ] && [[ "$output" == *"dropped 3 source PNG"* ]] \
            && [ -f "$STAGE/$p/prerendered/splash-3d-dark-$splash.bin" ] \
            && [ ! -e "$STAGE/$p/prerendered/splash-3d-dark-$gone.bin" ] \
            && [ ! -e "$STAGE/$p/prerendered/splash-3d-dark-ultrawide.bin" ] \
            && [ ! -e "$STAGE/$p/helixscreen-logo-3d-light.png" ] \
            && [ -f "$STAGE/$p/printers/prerendered/creality-k2-$res.bin" ] \
            && [ ! -e "$STAGE/$p/printers/prerendered/creality-k2-$other.bin" ] \
            && [ -f "$STAGE/$p/printers/prerendered/generic-corexy-$res.bin" ] \
            && [ ! -e "$STAGE/$p/printers/voron-v2.png" ] \
            || { echo "row $row: $output"; return 1; }
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE"
        [ "$status" -eq 0 ] && [[ "$output" == *"removed 0 file(s)"* ]] || { echo "row $row, second run: $output"; return 1; }
    done

    # A runtime panel can still need the 3D logo PNG; no package needs a listed fixture.
    make_stage
    before="$(find "$STAGE" -type f | wc -l)"
    mkdir -p "$STAGE/$p/units/a/4" && echo x | tee "$STAGE/$p/printer_200.png" > "$STAGE/$p/units/a/4/manifest.json"
    run python3 "$DERIVE" prune-assets pi "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    contains "not known until runtime" "$output"
    [ "$(find "$STAGE" -type f | wc -l)" -eq "$before" ] || fail "pruned a variable-panel package"
}

@test "prune: KEEPS source PNGs when a printer has no render at that size" {
    # The PNG is the fallback for art with no render, a splash canvas included.
    make_stage
    echo x > "$STAGE/assets/images/printers/exotic-printer.png"
    rm "$STAGE/assets/images/prerendered/splash-3d-dark-medium.bin"
    run python3 "$DERIVE" prune-assets k2 "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    contains "kept source PNGs" "$output"
    [ "$(ls "$STAGE/assets/images" | grep logo-3d)" = "helixscreen-logo-3d-dark.png" ] || fail "wrong 3D logo kept"
    [ -f "$STAGE/assets/images/printers/exotic-printer.png" ] || fail "uncovered PNG was pruned"
    [ -f "$STAGE/assets/images/printers/voron-v2.png" ] || fail "covered PNG pruned despite the hold"
}

@test "prune: candidate boards bound a variable panel's package" {
    # mips is one binary for the K1 and the AD5X, both 800x480 effective.
    make_stage
    run python3 "$DERIVE" prune-assets mips "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    run ls "$STAGE/assets/images/prerendered"
    contains "splash-3d-dark-medium.bin" "$output"
    contains "splash-3d-dark-small.bin" "$output"
    lacks "splash-3d-dark-micro.bin" "$output"
    lacks "splash-3d-dark-xlarge.bin" "$output"
    [ -f "$STAGE/assets/images/printers/prerendered/voron-v2-300.bin" ] || fail "pruned the tier both boards select"
    [ -f "$STAGE/assets/images/printers/prerendered/voron-v2-150.bin" ] || fail "pruned the K1 hedge tier"
    run ls "$STAGE/assets/images/printers"
    lacks ".png" "$output"
}

@test "prune: a missing staged root is an error, not a silent success" {
    run python3 "$DERIVE" prune-assets k2 "$WORK/no-such-release"
    [ "$status" -ne 0 ] || fail "prune reported success for a root that does not exist"
}

@test "prune: tracker music ships only where the player is compiled in" {
    local platform kept
    for platform in k2 ad5x; do
        make_stage
        mkdir -p "$STAGE/assets/sounds"
        echo x > "$STAGE/assets/sounds/theme.mod"
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE"
        [ "$status" -eq 0 ] || fail "$platform: prune failed: $output"
        kept=no; [ ! -f "$STAGE/assets/sounds/theme.mod" ] || kept=yes
        [ "$platform $kept" = "k2 no" ] || [ "$platform $kept" = "ad5x yes" ] || fail "$platform: kept=$kept"
    done
}

@test "the splash generator's canvas list matches the manifest" {
    run python3 - <<'EOF'
import json, re, sys
src = open("scripts/gen_splash_3d.py").read()
block = re.search(r"SCREEN_SIZES = \[(.*?)\]", src, re.S).group(1)
gen = {m[0]: (int(m[1]), int(m[2])) for m in re.findall(r'\("([a-z_-]+)",\s*(\d+),\s*(\d+),', block)}
classes = json.load(open("assets/config/platforms.json"))["size_classes"]
widths = classes["splash_composite_width"]
heights = classes["splash_composite_height"]
bad = [f"{k}: generator {w}x{h}, manifest {widths.get(k)}x{heights.get(k)}"
       for k, (w, h) in gen.items() if (widths.get(k), heights.get(k)) != (w, h)]
missing = [k for k in set(heights) | set(widths) if k not in gen]
if bad or missing:
    print("MISMATCH " + "; ".join(bad + [f"manifest class {k} has no canvas" for k in missing]))
    sys.exit(1)
print("OK %d classes" % len(gen))
EOF
    [ "$status" -eq 0 ] || fail "$output"
    contains "OK" "$output"
}

make_font_stage() {
    make_stage
    mkdir -p "$STAGE/assets/fonts/cjk/filename" "$STAGE/assets/fonts/cjk/hangul"
    for px in 10 11 12 14 16 18 20 24 26 28 32 36 40 48 64; do
        echo x > "$STAGE/assets/fonts/cjk/filename/noto_sans_cjk_filename_$px.bin"
        echo x > "$STAGE/assets/fonts/cjk/hangul/noto_sans_hangul_$px.bin"
    done
}

@test "prune: refuses a package missing a filename glyph size its panel draws" {
    make_font_stage
    rm "$STAGE/assets/fonts/cjk/filename/noto_sans_cjk_filename_16.bin"
    run python3 "$DERIVE" prune-assets ad5m "$STAGE"
    [ "$status" -ne 0 ] || fail "pruned a package that cannot draw 16px filenames: $output"
    contains "noto_sans_cjk_filename_16.bin" "$output"
}

@test "prune: keeps the Hangul sizes a panel draws and refuses a missing one" {
    make_font_stage
    run python3 "$DERIVE" prune-assets ad5m "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    [ -f "$STAGE/assets/fonts/cjk/hangul/noto_sans_hangul_16.bin" ] || fail "dropped 16px: $output"
    [ ! -f "$STAGE/assets/fonts/cjk/hangul/noto_sans_hangul_64.bin" ] || fail "kept 64px: $output"
    rm "$STAGE/assets/fonts/cjk/hangul/noto_sans_hangul_16.bin"
    run python3 "$DERIVE" prune-assets ad5m "$STAGE"
    [ "$status" -ne 0 ] || fail "pruned a package that cannot draw 16px Hangul: $output"
    contains "noto_sans_hangul_16.bin" "$output"
}

make_ui_font_stage() {
    make_font_stage
    git ls-files 'assets/fonts/cjk/*.bin' | grep -vE '/(filename|hangul)/' | while read -r f; do
        echo x > "$STAGE/assets/fonts/cjk/$(basename "$f")"
    done
}

@test "prune: a font tier 4 build keeps exactly the CJK bins its face table maps" {
    make_ui_font_stage
    run python3 "$DERIVE" prune-assets ad5m "$STAGE" 4
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    run ls "$STAGE/assets/fonts/cjk"
    contains "noto_sans_cjk_28.bin" "$output"
    contains "noto_sans_cjk_18.bin" "$output"
    lacks "noto_sans_cjk_32.bin" "$output"
    lacks "noto_sans_cjk_48.bin" "$output"
    [ "$(ls "$STAGE"/assets/fonts/cjk/*.bin | wc -l)" -eq 11 ] || fail "tier 4 kept: $output"
}

@test "prune: refuses a package missing a CJK bin its build loads" {
    make_ui_font_stage
    rm "$STAGE/assets/fonts/cjk/noto_sans_cjk_28.bin"
    run python3 "$DERIVE" prune-assets ad5m "$STAGE" 4
    [ "$status" -ne 0 ] || fail "pruned a package its build cannot draw 28px CJK from: $output"
    contains "noto_sans_cjk_28.bin" "$output"
}

@test "prune: every filename size a label reaches at any UI scale ships in every package" {
    for platform in pi pi32 ad5m cc1 mips k2 snapmaker-u1 x86 x86-desktop; do
        tier=$(scratch_make -s PLATFORM_TARGET="$platform" print-var-HELIX_MAX_FONT_TIER | tail -n1)
        make_ui_font_stage
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE" "$tier"
        [ "$status" -eq 0 ] || fail "$platform prune failed: $output"
        run python3 - "$platform" "$tier" "$STAGE" <<'PY'
import os, re, sys
sys.path.insert(0, "scripts"); sys.path.insert(0, "scripts/translations")
import platform_manifest as pm, cjk_filename_fonts as cf
platform, tier, stage = sys.argv[1], int(sys.argv[2]), sys.argv[3]
m = pm.load()
panels = pm.candidate_panels(m, platform)
tiers = {pm.font_breakpoint(m, *pm.effective_resolution(e)) for e in panels} or set(cf.TIERS)
text = open("ui_xml/globals.xml", encoding="utf-8").read()
reach = {l.split(":")[0]: l.split(":")[1].split()
         for l in open("scripts/translations/font_scale_reach.txt") if ":" in l}
linked = {f: px for f, _b, px in cf.face_rows(tier)}
registered = {cf.TIERS[int(l.split(":")[0])]: set(l.split(":")[1].split())
              for l in open("scripts/translations/registered_text_fonts.txt") if ":" in l}
missing = []
for t in tiers:
    for token in cf.FILENAME_FONT_TOKENS:
        face = re.search(f'name="{token}_{t}" value="([a-z0-9_]+)"', text).group(1)
        for f in reach[face]:
            usable = f in linked and (f == face or f in registered[t])
            path = f"{stage}/assets/fonts/cjk/filename/noto_sans_cjk_filename_{linked[f]}.bin" if usable else None
            if path and not os.path.isfile(path):
                missing.append(f"{t}:{token}->{f}")
print(" ".join(missing))
PY
        [ -z "$output" ] || fail "$platform (tier $tier) lacks bins for: $output"
    done
}

@test "the splash generator accepts every class a platform can select" {
    # A platform selecting a class the generator refuses would fail the package
    # build rather than ship wrong, but it fails late and opaquely.
    run python3 "$DERIVE" list
    [ "$status" -eq 0 ] || fail "list failed"
    local names
    names="$(python3 -c "
import re
src = open('scripts/gen_splash_3d.py').read()
block = re.search(r'SCREEN_SIZES = \[(.*?)\]', src, re.S).group(1)
print(' '.join(re.findall(r'\(\"([a-z_-]+)\",', block)))")"
    for p in $output; do
        run python3 "$DERIVE" splash-3d-sizes "$p"
        for cls in $output; do
            case " $names " in
                *" $cls "*) ;;
                *) fail "$p selects '$cls' but gen_splash_3d.py cannot generate it" ;;
            esac
        done
    done
}

@test "gate: names a root the app reads but the uninstaller never removes" {
    # Built in the sandbox rather than pointed at a real drift: the finding this
    # pins is one the tree is supposed to have none of, so borrowing a live
    # example makes the case disappear the moment someone fixes it.
    make_tree
    python3 - "$TREE/include/helix_install_roots.h" <<'EOF'
import io, sys
p = sys.argv[1]
s = io.open(p, encoding="utf-8").read()
s = s.replace('inline constexpr const char* kInstallRoots[] = {',
              'inline constexpr const char* kInstallRoots[] = {\n    "/unswept/helixscreen",',
              1)
io.open(p, "w", encoding="utf-8").write(s)
EOF
    run python3 "$GATE" --quiet --root "$TREE"
    contains "/unswept/helixscreen is searched by the app as a payload root" "$output"
}
