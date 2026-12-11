# Live filament artwork

An optional RGBA mask gives a shipped printer picture live winding colors without
recoloring its frame, spool flanges, labels or tubes. Images without an authored
mask and user-selected custom pictures retain their original appearance.

The mask shares the source picture’s aspect ratio and transparent background,
with integer rounding allowed. Ship at the largest display tier (300 px high
for AD5X); the decoder owns one RGBA buffer, without a vector copy. Its red
channel is a **one-based global slot index**, green is winding brightness (0â€“255), and
alpha is coverage. Red zero leaves hardware unchanged. Keep label edges hard:
interpolating the red channel would turn one lane into another. Runtime sampling
is nearest-neighbor, including when the picture is loaded from its smaller tier.

A mask label is `global_index + 1`, independent of unit/vector order. For
`flashforge-adventurer-5x`, the owner-reported port mapping in this view is:

| Lane | Position |
| --- | --- |
| 1 | Top front |
| 2 | Bottom front |
| 3 | Bottom rear |
| 4 | Top rear |

Known empty lanes remove their winding pixels rather than displaying a remembered
color. Where the mask has an empty-only silhouette it removes the entire spool;
otherwise the photographed flanges remain. Unknown metadata leaves the original
pixels intact. Material colors come from the existing backend-neutral slot view.

The shared exact-size image cache serves both Home and Print Status. It takes an
immutable palette snapshot before background work; color changes select another
cache key, and an older in-flight palette cannot replace the current picture.
Unchanged slot updates cause no image regeneration. The normal image cache pruning
also covers palette variants. No printer command is sent by this feature.

The blue channel optionally labels a full spool silhouette by slot. It is removed
only when that slot is known empty, so a loaded black spool remains distinct
from an absent spool. Foreground printer and reel hardware are excluded.

Use neutral illumination for winding brightness, not the photographed filament’s
luminance. In particular, black source windings must not make a white palette
render charcoal. Keep rear-lane median brightness comparable to the front lanes.

The port mapping is confirmed by the owner and the installed screen comparison;
a dedicated real-printer photo with four distinct, labeled ports is still needed
for independent upstream verification. Do not treat generated artwork as evidence.

If mask decoding, dimensions or labels fail validation, log the failure and cache
the plain image at the requested size. Palette changes retain the displayed image
until the replacement cache is ready; unknown filament metadata preserves source
pixels rather than inventing a gray spool.
