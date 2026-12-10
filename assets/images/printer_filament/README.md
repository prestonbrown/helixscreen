# Live filament artwork

An optional RGBA mask gives a shipped printer picture live winding colors without
recoloring its frame, spool flanges, labels or tubes. Images without an authored
mask and user-selected custom pictures retain their original appearance.

The mask has the source picture's dimensions and transparent background. Its red
channel is a **one-based physical lane**, green is winding brightness (0–255), and
alpha is coverage. Red zero leaves hardware unchanged. Keep label edges hard:
interpolating the red channel would turn one lane into another. Runtime sampling
is nearest-neighbor, including when the picture is loaded from its smaller tier.

For `flashforge-adventurer-5x`, the physical order in this three-quarter view is:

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
