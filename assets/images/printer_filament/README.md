# Live filament artwork

An optional RGBA mask gives a shipped printer picture live winding colors without
recoloring its frame, spool flanges, labels or tubes. A picture opts in by having a
mask here named after it (`<image>.png`); no C++ change is needed. Pictures without a
mask, and user-selected custom pictures, keep their original appearance.

## The mask

- **Red** is a one-based global slot index: label = backend global slot index + 1,
  independent of unit or vector order. Zero leaves the pixel unchanged. At most 16
  labels (`PrinterImageFilamentPalette::kMaxSlots`); a higher label rejects the mask.
- **Green** is winding brightness (0-255), neutral shading rather than the photographed
  filament's own luminance, so a white palette never renders charcoal on a black spool.
- **Blue** optionally labels a whole spool silhouette by slot. It is removed only when
  that slot is known empty, so a loaded black spool stays distinct from an absent one.
  Foreground printer and reel hardware stay unlabeled.
- **Alpha** is coverage.

Label edges stay hard: interpolating the red channel would turn one lane into another.
The mask shares the source picture's aspect ratio (integer rounding allowed) and ships
at the largest display tier, 300 px high; runtime sampling is nearest-neighbor, so one
mask serves every tier.

At runtime, a known empty lane loses its winding pixels instead of showing a
remembered color, unknown metadata keeps the photo's pixels, and a slot past the end
of the palette counts as unknown. Material colors come from the backend-neutral slot
view. No printer command is sent by this feature.

The exact-size image cache serves Home and Print Status. It takes an immutable palette
snapshot before the background work; each palette has its own cache entry, and an
older in-flight palette never replaces the current picture. Unchanged slot updates
regenerate nothing, and the normal cache pruning covers palette variants. A mask that
fails to decode or validate is logged and the plain image is cached instead.

## The sidecar

Every mask has a sidecar that says what its labels mean: its spec,
`scripts/printer_filament_specs/<image>.json`. It lives outside `assets/` because
the app never reads it. The tests do.

| Field | Meaning |
| --- | --- |
| `source` | The picture in `assets/images/printers/` the mask belongs to |
| `lanes[]` | `label`, physical `position` ("top front"), `point`: a source-image pixel inside that lane's winding, `evidence` for this lane, optional `silhouette_point` inside its blue silhouette; plus the authoring shapes below |
| `hardware_points` | Source-image pixels that must stay fully unlabeled (printer body, flanges) |
| `provenance` | `status` (`confirmed`, `owner-reported` or `unconfirmed`), `evidence` (links, photos), `note` |

A hand-made mask gets a sidecar with the same fields and no shapes.

Current masks:

| Picture | Lanes | Status |
| --- | --- | --- |
| `flashforge-adventurer-5x` | 1 top front, 2 bottom front, 3 bottom rear, 4 top rear | Confirmed by an owner photo (#2309); the 1/4 order is owner-reported |
| `elegoo-centauri-carbon-2` | 1 top front, 2 bottom front, 3 bottom rear, 4 top rear | Unconfirmed: from the tube colors at the CANVAS ports in Elegoo's render |
| `anycubic-kobra-s1-max` | 1 left, 2 center left, 3 center right, 4 right | Confirmed by the port numbers molded on the ACE 2 Pro in Anycubic's component photo |
| `creality-k2-cfs`, `creality-k2-plus-cfs`, `creality-k2-pro-cfs` | 1 left, 2 center left, 3 center right, 4 right | Unconfirmed: A-D left to right from the screen's slot order; no source shows the physical bays |

## Authoring a mask

`scripts/printer_filament_mask.py` builds the mask from its spec in
`scripts/printer_filament_specs/<image>.json`:

```bash
.venv/bin/python scripts/printer_filament_mask.py scripts/printer_filament_specs/<image>.json --preview /tmp/preview.png
.venv/bin/python scripts/printer_filament_mask.py --all
```

Besides the sidecar fields, each lane of a spec has:

- `winding`: `include` and `exclude` shapes in source-image pixels (`{"rect": [x0, y0, x1, y1]}`,
  `{"ellipse": [cx, cy, rx, ry]}`, `{"polygon": [[x, y], ...]}`), and an optional
  `select` color rule on the photo: `hue` (degrees, may wrap), `min_saturation`,
  `max_saturation`, `luminance` (0-255 range). Hue picks out a colored winding from
  its flanges; a grey or black winding needs a tight shape instead.
- `silhouette`: optional shapes for the blue channel.

Optional top-level `tier_height` (default 300) and `shade` (`median`, `spread`,
`max_gain`). Lanes are listed front to back: a pixel two lanes claim belongs to the
earlier one. Shading is the photo's luminance rescaled per lane to a common median, so
every lane renders the same color at the same brightness. `--preview` writes the
picture recolored with a fixed test palette.

## Adding a printer

1. Find out which physical position each slot feeds: a photo of the real printer with
   distinct colors loaded, the manual, or the manufacturer's own pictures. Record it in
   `provenance` and each lane's `evidence`; if nothing confirms it, say `unconfirmed`
   and explain the guess in `note`.
2. Write the spec, run the tool with `--preview`, and look at the preview against the
   photo. Generated art is never evidence of lane positions.
3. Run `.venv/bin/python -m pytest tests/python/test_printer_filament_mask.py`. It
   checks every mask here against its sidecar, and fails a mask without one or a
   sidecar without a mask: aspect and tier, RGBA, each lane point
   carries its label at full coverage, hardware points stay empty, the labels are
   exactly the sidecar's lanes, blue labels are a subset, every lane's median shade is
   within 80% of the others, and a generated mask still matches its spec.
4. Commit the spec and the mask together.

`scripts/trim_printer_images.py` keeps masks in step with a re-cropped picture: it
moves the spec's coordinates by the crop and rebuilds the mask. It refuses to crop a
picture whose mask has no spec or a hand-made one, and names the mask.
