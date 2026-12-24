// Test piece: an octagonal ring measured across its flats in four directions,
// outside (SIZE) and inside (SIZE - 24). Change SIZE, never the slicer's scale: the tabs,
// slots and posts fit a caliper and stay the same. Overall width is SIZE + 12.
// Each direction has two parallel measuring lines, one per kind of reading, and each line
// has a jaw slot between two tabs at both ends:
// - outside (y = +OUT_Y): the beam rests on two tall posts, so the long jaws touch the ring
//   below the relief at their root, and the display housing hangs clear of the tabs.
// - inside (y = -IN_Y): the short upper jaws point down and the beam's bare edge between
//   them rests on two bars standing in the bore, joined to the ring by the slot's tabs.
//   The ring is cut down where the display housing hangs, so the bars can stay low enough
//   for short jaws and still clear a deep housing.
SIZE = 112;          // the generator overrides this per ring
OUT = SIZE; INN = SIZE - 24; H = 6; CH = 1.0;
SLOT = 4.25;         // jaws run to about 3.5 mm, with room to move
TAB_W = 4; TAB_L = 6;
FUNNEL = 0.8;        // the slot's top edges open this much, to lead the jaw in
GAP = 1.2;           // the tabs are cut back here, so a rounded print corner never lifts the jaw
PITCH = 3.9; DOT = 2.7; RAISE = 0.72;
STROKE = 1.3;        // two lines of a 0.6 nozzle; a thinner stroke prints as a blob or not at all
CUT = 0.7;           // how deep the sizes are cut into the posts and bars
 POST = 16; POST_W = 5; POST_FOOT = 1.5;
REST = 8.5; REST_IN = 9.5; REST_W = 4;   // the jaw's root stays clear of the bar
CUT_X = 7; CUT_Z = 3; CUT_HALF = 11.5;   // the cut under the housing: from the inner face, floor, half width
MID = (OUT + INN) / 4;
BIG = SIZE >= 100;
OUT_Y = 12;
IN_Y = BIG ? 6.3 : 2.2;   // neighboring bars must not meet at a corner
LO = BIG ? -17.4 : -13.6; HI = OUT_Y - POST_W/2 - POST_FOOT - 0.4;   // raised markings fit between these
STRIP = INN/2 + (CH + CUT_X) / 2;   // middle of the full-height strip along the inner edge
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
module tabs(outside) for (m = [0, 1]) mirror([0, m, 0]) difference() {
    lo = SLOT / 2; hi = SLOT / 2 + TAB_W;
    union() {
        if (outside) {
            block(OUT/2 - 2, OUT/2 + TAB_L, lo + GAP, hi);
            block(OUT/2 + GAP, OUT/2 + TAB_L, lo, hi);
        } else {
            block(INN/2 - REST_IN - REST_W, INN/2 + 2, lo + GAP, hi);
            block(INN/2 - REST_IN - REST_W, INN/2 - GAP, lo, hi);
        }
    }
    translate([outside ? OUT/2 : INN/2 - REST_IN, lo, H]) rotate([45, 0, 0])
        cube([outside ? TAB_L + 1 : REST_IN, FUNNEL * sqrt(2), FUNNEL * sqrt(2)], center = false);
}
// Both ends of every direction. Mirroring keeps a measuring line straight across the ring.
module ends() for (k = [0:3]) rotate(k * 45) for (m = [0, 1]) mirror([m, 0, 0]) children();
module post() translate([MID, OUT_Y, H]) {
    l = (OUT - INN)/2 - 2*CH - 0.8;
    hull() {
        translate([-l/2, -POST_W/2 - POST_FOOT, 0]) cube([l, POST_W + 2*POST_FOOT, 0.01]);
        translate([-l/2, -POST_W/2, 2*POST_FOOT]) cube([l, POST_W, 0.01]);
    }
    translate([-l/2, -POST_W/2, 0]) cube([l, POST_W, POST]);
}
// Stands on the bed across the inboard end of the inside slot.
module rest() translate([INN/2 - REST_IN - REST_W, 0, 0]) {
    w = SLOT/2 + TAB_W;
    translate([0, -w, CH]) cube([REST_W, 2*w, H + REST - CH]);
    hull() {
        translate([0.6, -w + 0.6, 0]) cube([REST_W - 1.2, 2*w - 1.2, 0.01]);
        translate([0, -w, CH]) cube([REST_W, 2*w, 0.01]);
    }
}
// Letters and digits as strokes along straight lines, so every line and every gap is wide
// enough to print. The box w by h is the strokes' middle, from 0,0.
module stroke(points, t) for (i = [0:len(points)-2]) hull()
    for (p = [points[i], points[i+1]]) translate(p) circle(d = t, $fn = 16);
function lines(c, w, h) = let (m = h/2, k = 0.7)
    c == "L" ? [[[0,h],[0,0],[w,0]]] :
    c == "F" ? [[[0,0],[0,h],[w,h]], [[0,m],[w*0.8,m]]] :
    c == "R" ? [[[0,0],[0,h],[w-k,h],[w,h-k],[w,m+k],[w-k,m],[0,m]], [[w*0.45,m],[w,0]]] :
    c == "B" ? [[[0,0],[0,h],[w-k,h],[w,h-k],[w,m+k],[w-k,m],[0,m]], [[w-k,m],[w,m-k],[w,k],[w-k,0],[0,0]]] :
    c == "1" ? [[[0,0],[0,h]]] :
    c == "2" ? [[[0,h],[w,h],[w,m],[0,m],[0,0],[w,0]]] :
    c == "6" ? [[[w,h],[0,h],[0,0],[w,0],[w,m],[0,m]]] :
    c == "8" ? [[[0,0],[0,h],[w,h],[w,0],[0,0]], [[0,m],[w,m]]] :
    c == "9" ? [[[w,m],[0,m],[0,h],[w,h],[w,0],[0,0]]] : [];
module glyph(c, w, h, t) for (l = lines(c, w, h)) stroke(l, t);
function wide(c, w) = c == "1" ? 0 : w;
function start(s, i, w, gap) = i == 0 ? 0 : start(s, i-1, w, gap) + wide(s[i-1], w) + gap;
// A number centered on 0,0; gap is from one digit's stroke middle to the next one's.
module number(s, w, h, t, gap) {
    all = start(s, len(s)-1, w, gap) + wide(s[len(s)-1], w);
    for (i = [0:len(s)-1]) translate([start(s, i, w, gap) - all/2, -h/2]) glyph(s[i], w, h, t);
}
module dots(n) {
    q = PITCH;
    p = n == 4 ? [[-q/2,-q/2],[q/2,-q/2],[-q/2,q/2],[q/2,q/2]] * 0.82
      : [for (i = [0:n-1]) [0, (i - (n-1)/2) * q]];
    for (c = p) translate(c) circle(d = DOT, $fn = 32);
}
// Along the inner edge, from the far end to the post: a side's initial, then its dots.
LW = 3.9; LH = 4.6;       // a letter's box; 5.9 mm tall with its stroke, on a 6 mm strip
module mark(c, n, a) rotate(a) {
    s = a < 180 ? 1 : -1;     // which way this end's outside line lies
    translate([STRIP, 0, H]) linear_extrude(RAISE) {
        if (len(c) > 0) translate([0, s * (LO + 3.2)]) rotate(-a)
            translate([-LW/2, -LH/2]) glyph(c, LW, LH, STROKE);
        translate([0, s * (len(c) > 0 ? LO + 8.6 + (n-1) * PITCH/2 : (LO + HI)/2)]) dots(n);
    }
}
// The sizes, each cut into what the beam rests on for that reading: the outside one into the
// post's face above the markings, the inside one into the bar's face toward the middle.
module sizes(a) rotate(a) {
    s = a < 180 ? 1 : -1;
    translate([MID, s * (OUT_Y - POST_W/2 + CUT), H + 2*POST_FOOT + 6.2])
        rotate([90, 0, s > 0 ? 0 : 180]) linear_extrude(CUT + 1) number(str(OUT), 2.6, 6.6, 1.2, 2.5);
    translate([INN/2 - REST_IN - REST_W + CUT, -s * IN_Y, H + REST/2 - 0.2])
        rotate([90, 0, -90]) linear_extrude(CUT + 1) number(str(INN), 3.3, 5.0, 1.2, 2.6);
}
module body() {
    difference() {
        ring();
        ends() translate([INN/2 + CUT_X, -IN_Y - CUT_HALF, CUT_Z])
            cube([20, CUT_HALF + min(CUT_HALF, IN_Y + HI), H]);
    }
    ends() { translate([0, OUT_Y, 0]) tabs(true); translate([0, -IN_Y, 0]) tabs(false); }
}
module marks() {
    mark("R", 1, 0);     mark("L", 1, 180);
    mark("B", 3, 90);    mark("F", 3, 270);
    mark("", 2, 45);     mark("", 2, 225);
    mark("", 4, 135);    mark("", 4, 315);
}
module part() difference() {
    union() { body(); translate([0, 0, -0.02]) { marks(); ends() { post(); translate([0, -IN_Y, 0]) rest(); } } }
    for (k = [0:7]) sizes(k * 45);
}
part();
