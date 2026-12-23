// Test piece: an octagonal ring measured across its flats in four directions,
// outside (SIZE) and inside (SIZE - 24). Change SIZE, never the slicer's scale: the tabs,
// gaps and pads fit a caliper and stay the same. Overall width is SIZE + 12.
// Each face has a slot for the caliper's jaw, outside and inside, between two tabs. The
// slots of a direction line up across the ring, so a caliper in both is square to the
// faces, and the ring hangs on it while the reading is taken. The beam rests on the
// raised pads, which clear the markings.
SIZE = 112;          // the generator overrides this per ring
OUT = SIZE; INN = SIZE - 24; H = 6; CH = 1.0;
SLOT = 4.25;         // jaws run to about 3.5 mm, with room to move
TAB_W = 4; TAB_L = 6;
FUNNEL = 0.8;        // the slot's top edges open this much, to lead the jaw in
GAP = 1.2;           // the tabs are cut back here, so a rounded print corner never lifts the jaw
PITCH = 3.4; DOT = 2.2; RAISE = 0.48; PAD = 0.96; PAD_W = 5;
// Markings sit beside the measuring line, on the tab side: raised ones
// under the caliper's beam would tip it.
MID = (OUT + INN) / 4;
FIT = min(1, (MID * tan(22.5) - 3.4) / 17.3);   // shrinks the markings on a small ring's faces
module oct(af, h) { rotate(22.5) cylinder(d = af / cos(22.5), h = h, $fn = 8); }
module flare(a, b, h) { rotate(22.5) cylinder(d1 = a / cos(22.5), d2 = b / cos(22.5), h = h, $fn = 8); }
module ring() difference() {
    union() {
        flare(OUT - 2*CH, OUT, CH);
        translate([0, 0, CH]) oct(OUT, H - 2*CH);
        translate([0, 0, H - CH]) flare(OUT, OUT - 2*CH, CH);
    }
    translate([0, 0, -1]) oct(INN, H + 2);
    translate([0, 0, -0.01]) flare(INN + 2*CH + 0.02, INN, CH + 0.01);
    translate([0, 0, H - CH]) flare(INN, INN + 2*CH + 0.02, CH + 0.01);
}
// A block with its bottom edges chamfered, clear of elephant foot. Spans x0..x1, y0..y1.
module block(x0, x1, y0, y1) hull() {
    translate([x0, y0, CH]) cube([x1 - x0, y1 - y0, H - CH]);
    translate([x0 + 0.6, y0 + 0.6, 0]) cube([x1 - x0 - 1.2, y1 - y0 - 1.2, CH]);
}
module tabs() for (m = [0, 1]) mirror([0, m, 0]) difference() {
    lo = SLOT / 2; hi = SLOT / 2 + TAB_W;
    union() {
        block(OUT/2 - 2, OUT/2 + TAB_L, lo + GAP, hi);
        block(OUT/2 + GAP, OUT/2 + TAB_L, lo, hi);
        block(INN/2 - TAB_L, INN/2 + 2, lo + GAP, hi);
        block(INN/2 - TAB_L, INN/2 - GAP, lo, hi);
    }
    for (x = [OUT/2, INN/2 - TAB_L - 1]) translate([x, lo, H]) rotate([45, 0, 0])
        cube([TAB_L + 1, FUNNEL * sqrt(2), FUNNEL * sqrt(2)], center = false);
}
// A side's initial and its dots, on the free half of its face, outward from the pad.
module mark(t, n, a) {
    side = a < 180 ? -1 : 1;
    first = len(t) > 0 ? 11.7 : 5.6;
    rotate(a) translate([MID, 0, H]) linear_extrude(RAISE) {
        if (len(t) > 0) translate([0, side * 6.9]) rotate(-a)
            text(t, size = 5.8, font = "DejaVu Sans:style=Bold", halign = "center", valign = "center");
        for (i = [0:n - 1]) translate([0, side * (first + i * PITCH * FIT)]) circle(d = DOT * FIT, $fn = 32);
    }
}
module pads() for (k = [0:7]) rotate(k * 45)
    translate([INN/2 + CH + 0.4, -PAD_W/2, H]) cube([(OUT - INN)/2 - 2*CH - 0.8, PAD_W, PAD]);
module body() {
    ring();
    for (k = [0:7]) rotate(k * 45) tabs();
}
module marks() {
    mark("R", 1, 0);     mark("L", 1, 180);
    mark("B", 3, 90);    mark("F", 3, 270);
    mark("", 2, 45);     mark("", 2, 225);
    // The two nominal sizes, each beside the edge it belongs to.
    for (n = [[INN, 2.6], [OUT, -2.6]]) translate([-3.6 - 8.6 * FIT, -MID + n[1], H]) linear_extrude(RAISE)
        text(str(n[0]), size = 4.1, font = "DejaVu Sans:style=Bold", halign = "center", valign = "center");
    mark("", 4, 135);    mark("", 4, 315);
}
module part() { body(); translate([0, 0, -0.02]) { marks(); pads(); } }
part();
