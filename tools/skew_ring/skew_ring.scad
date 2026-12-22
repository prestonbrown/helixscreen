// Test piece: an octagonal ring measured across its flats in four directions,
// outside (SIZE) and inside (SIZE - 24). Change SIZE, never the slicer's scale: the tabs,
// gaps and pads fit a caliper and stay the same. Overall width is SIZE + 12.
// Each face has a stop tab, outside and inside. The flat back of the caliper jaw goes
// against it. A direction's two outer tabs sit on one side of its measuring line and its
// two inner tabs on the other, because the caliper is rolled over to use its inside jaws.
// Both ends are the same distance from the line, so a caliper touching both is square to
// the faces. The beam rests on the raised pads, which clear the markings.
SIZE = 112;          // the generator overrides this per ring
OUT = SIZE; INN = SIZE - 24; H = 6; CH = 1.0;
STOP = 2;            // from the measuring line to the stop surface: half a jaw's thickness
TAB_W = 5; TAB_L = 6;
GAP = 1.2;           // the stop is cut back here, so a rounded print corner never lifts the jaw
PITCH = 3.4; DOT = 2.2; TEXT = 4.6; RAISE = 0.48; PAD = 0.96; PAD_W = 5;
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
module tabs(side) {
    lo = -STOP - TAB_W; hi = -STOP;
    s = side;        // which side of the measuring line, the same in space at both ends
    module at(s, x0, x1, y0, y1) block(x0, x1, s > 0 ? y0 : -y1, s > 0 ? y1 : -y0);
    at(s, OUT/2 - 2, OUT/2 + TAB_L, lo, hi - GAP);
    at(s, OUT/2 + GAP, OUT/2 + TAB_L, lo, hi);
    at(-s, INN/2 - TAB_L, INN/2 + 2, lo, hi - GAP);
    at(-s, INN/2 - TAB_L, INN/2 - GAP, lo, hi);
}
module mark(t, n, a, turn) {
    side = a < 180 ? 1 : -1;
    rotate(a) translate([MID, side * (-3.6 - 8.6 * FIT), H]) rotate(turn - a) linear_extrude(RAISE) scale(FIT) {
        if (len(t) > 0) translate([0, 1.5]) scale([0.76, 1])
            text(t, size = TEXT, font = "DejaVu Sans:style=Bold", halign = "center", valign = "center");
        for (i = [0:n - 1]) translate([(i - (n - 1) / 2) * PITCH, len(t) > 0 ? -2.9 : 0]) circle(d = DOT, $fn = 32);
    }
}
module pads() for (k = [0:7]) rotate(k * 45)
    translate([INN/2 + CH + 0.4, -PAD_W/2, H]) cube([(OUT - INN)/2 - 2*CH - 0.8, PAD_W, PAD]);
module body() {
    ring();
    for (k = [0:3]) { rotate(k * 45) tabs(1); rotate(k * 45 + 180) tabs(-1); }
}
module marks() {
    mark("RIGHT", 1, 0, 90);    mark("LEFT", 1, 180, 90);
    mark("BACK", 3, 90, 0);     mark("FRONT", 3, 270, 0);
    mark("", 2, 45, 135);       mark("", 2, 225, 135);
    // The two nominal sizes, each beside the edge it belongs to.
    for (n = [[INN, 2.6], [OUT, -2.6]]) translate([-3.6 - 8.6 * FIT, -MID + n[1], H]) linear_extrude(RAISE)
        text(str(n[0]), size = 4.1, font = "DejaVu Sans:style=Bold", halign = "center", valign = "center");
    mark("", 4, 135, 45);       mark("", 4, 315, 45);
}
module part() { body(); translate([0, 0, -0.02]) { marks(); pads(); } }
part();
