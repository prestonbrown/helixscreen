#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_hand_rolled_swatch.py, the ratchet keeping color
# swatches on the one swatch painter (docs/devel/COLOR_SWATCHES.md).

load helpers

GATE="scripts/check_hand_rolled_swatch.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/src/ui" "$ROOT/src/ui/components" "$ROOT/ui_xml/components"
    : > "$ROOT/base.txt"
}

run_gate() {
    run python3 "$GATE" --root "$ROOT" --baseline "$ROOT/base.txt"
}

@test "catches every hand-rolled swatch shape and names it" {
    cat > "$ROOT/ui_xml/bound.xml" <<'XML'
<component><view extends="lv_obj">
  <lv_obj name="spool" width="20" height="20" style_radius="9999" style_bg_opa="255">
    <bind_style_prop prop="bg_color" subject="slot_color"/>
  </lv_obj>
</view></component>
XML
    printf '<component><view extends="lv_obj"><lv_obj name="disc" style_radius="9999" style_bg_color="$color"/></view></component>\n' \
        > "$ROOT/ui_xml/prop.xml"
    printf '<component><view extends="lv_obj"><lv_obj name="seated_swatch" style_radius="9999" style_bg_opa="255"/></view></component>\n' \
        > "$ROOT/ui_xml/named.xml"
    cat > "$ROOT/src/ui/slot.cpp" <<'CPP'
void paint(lv_layer_t* layer, const SlotInfo& slot, lv_area_t a) {
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_hex(slot.color_rgb);
    dsc.radius = LV_RADIUS_CIRCLE;
    lv_draw_rect(layer, &dsc, &a);
}
CPP
    # <file> <fill>: an lv_obj circle painted with that color.
    circle() {
        printf 'void f(lv_obj_t* o) {\n    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);\n    lv_obj_set_style_bg_color(o, %s, 0);\n}\n' "$2" > "$ROOT/src/ui/$1"
    }
    circle rgb.cpp 'lv_color_hex(filament_rgb)'
    circle led.cpp led_color
    # A word that merely contains "led".
    circle word.cpp 'theme_manager_get_color("disabled")'
    run_gate
    [ "$status" -eq 1 ] || fail "$output"
    local want
    for want in bound.xml:xml-bound-circle prop.xml:xml-bound-circle named.xml:xml-named-swatch \
        slot.cpp:cpp-circle-fill rgb.cpp:cpp-circle-fill led.cpp:cpp-circle-fill; do
        contains "$want" "$output" || { echo "not caught: $want"; return 1; }
    done
    lacks "word.cpp" "$output"
}

@test "fails above a nonzero baseline, passes at it, and fails below it only at a push" {
    printf '<component><view extends="lv_obj"><lv_obj name="a_swatch" style_radius="9999"/><lv_obj name="b_swatch" style_radius="9999"/></view></component>\n' \
        > "$ROOT/ui_xml/x.xml"
    printf '1 ui_xml/x.xml:xml-named-swatch\n' > "$ROOT/base.txt"
    run_gate
    [ "$status" -eq 1 ] || fail "two sites over a baseline of one passed"
    printf '2 ui_xml/x.xml:xml-named-swatch\n' > "$ROOT/base.txt"
    run_gate
    [ "$status" -eq 0 ] || fail "two sites at a baseline of two failed: $output"
    printf '3 ui_xml/x.xml:xml-named-swatch\n' > "$ROOT/base.txt"
    run_gate
    [ "$status" -eq 0 ] || fail "below baseline failed: $output"
    contains "lowered" "$output"
}
