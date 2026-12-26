#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Read assets/config/platforms.json and answer derived questions about a platform.

Build-time counterpart to src/content/prerender_size_class.cpp. Both evaluate the
same ladder, which lives as data in the manifest's "size_classes" section, and
tests/unit/test_prerender_size_class.cpp asserts the compiled selector agrees
with it so the two cannot drift apart.

Used as a library by scripts/check_platform_manifest.py and as a CLI by
mk/images.mk, which asks it which splash classes a platform needs:

    scripts/platform_manifest.py splash-3d-sizes k2   -> medium
    scripts/platform_manifest.py splash-3d-sizes k1   -> medium small
    scripts/platform_manifest.py splash-3d-sizes mips -> medium small (its candidate boards)
    scripts/platform_manifest.py splash-3d-sizes pi   -> (empty: every class)
"""

import functools
import json
import os
import re
import sys
from pathlib import Path

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "translations"))
import cjk_filename_fonts  # noqa: E402
import hangul_fonts  # noqa: E402

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

MANIFEST_PATH = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "assets",
    "config",
    "platforms.json",
)


class ManifestError(Exception):
    pass


def load(path=MANIFEST_PATH):
    with open(path) as f:
        return json.load(f)


def platform(manifest, platform_id):
    try:
        return manifest["platforms"][platform_id]
    except KeyError:
        known = ", ".join(sorted(manifest["platforms"]))
        raise ManifestError(f"unknown platform {platform_id!r}; known: {known}")


def has_fixed_panel(entry):
    """A platform whose panel geometry is known at package time."""
    panel = entry.get("panel", {})
    return not panel.get("variable", False) and "width" in panel and "height" in panel


def effective_resolution(entry):
    """Panel geometry after software rotation, as the app will see it.

    K1 and K2 ship portrait panels used rotated, so the panel size and the
    resolution that selects an asset are not the same number.
    """
    panel = entry["panel"]
    w, h = panel["width"], panel["height"]
    if panel.get("rotate", 0) in (90, 270):
        return h, w
    return w, h


def _match(rule, width, height):
    narrow = min(width, height) if height else width
    if "min_width" in rule and width < rule["min_width"]:
        return False
    if "max_width" in rule and width > rule["max_width"]:
        return False
    if "min_height" in rule and height < rule["min_height"]:
        return False
    if "max_height" in rule and height > rule["max_height"]:
        return False
    if "min_narrow" in rule and narrow < rule["min_narrow"]:
        return False
    if "max_narrow" in rule and narrow > rule["max_narrow"]:
        return False
    return True


def _first_match(rules, width, height, key):
    for rule in rules:
        if _match(rule, width, height):
            return rule[key]
    raise ManifestError(f"no rule matched {width}x{height}; the ladder needs a catch-all")


def splash_class(manifest, width, height):
    """The size class a resolution selects. One ladder for 2D and 3D alike."""
    return _first_match(manifest["size_classes"]["splash"], width, height, "class")


def font_breakpoint(manifest, width, height):
    """The breakpoint tier the panel's fonts come from: the splash ladder's
    cramped-axis rules, without the rules that pick a canvas by shape."""
    rules = [r for r in manifest["size_classes"]["splash"] if set(r) <= {"class", "max_narrow"}]
    return _first_match(rules, width, height, "class")


def _package_sizes(manifest, platform_id, by_tier):
    """The union of @p by_tier over the tiers this package's panels use: every
    tier when the panel is unbounded."""
    panels = candidate_panels(manifest, platform_id)
    if panels:
        tiers = {font_breakpoint(manifest, *effective_resolution(entry)) for entry in panels}
    else:
        tiers = set(by_tier)
    return sorted({px for t in tiers for px in by_tier[t]})


def filename_font_sizes_for(manifest, platform_id, max_font_tier=None):
    """Pixel sizes of the CJK filename glyphs this package can draw at any UI
    scale, in a build of @p max_font_tier (every face when None)."""
    tier = cjk_filename_fonts.MAX_FONT_TIER if max_font_tier is None else max_font_tier
    return _package_sizes(manifest, platform_id,
                          cjk_filename_fonts.sizes_by_tier(Path(REPO_ROOT), tier))


def hangul_font_sizes_for(manifest, platform_id, max_font_tier=None):
    """The same for the Hangul bins, over the text styles that show user text."""
    tier = cjk_filename_fonts.MAX_FONT_TIER if max_font_tier is None else max_font_tier
    return _package_sizes(manifest, platform_id, hangul_fonts.sizes_by_tier(Path(REPO_ROOT), tier))


def _prune_sized_bins(platform_id, bin_dir, keep, what):
    """(doomed paths) for the .bin fonts under @p bin_dir outside @p keep. Raises
    when a kept one is not staged, so a prune can never ship without one."""
    staged = set(os.listdir(bin_dir)) if os.path.isdir(bin_dir) else set()
    missing = sorted(keep - staged)
    if missing:
        raise ManifestError(f"{platform_id}: {what} font(s) its panel draws are not "
                            f"staged: {', '.join(missing)}")
    return [os.path.join(bin_dir, n) for n in sorted(staged)
            if n.endswith(".bin") and n not in keep]


def _prune_cjk_filename_fonts(manifest, platform_id, root, max_font_tier):
    """(doomed paths, notes) for the CJK filename bins."""
    if not os.path.isdir(os.path.join(root, "assets", "fonts", "cjk")):
        return [], ["no CJK fonts staged"]
    wanted = filename_font_sizes_for(manifest, platform_id, max_font_tier)
    doomed = _prune_sized_bins(platform_id,
                               os.path.join(root, str(cjk_filename_fonts.FILENAME_BIN_DIR)),
                               {cjk_filename_fonts.bin_name(px) for px in wanted},
                               "CJK filename")
    return doomed, [f"keeping CJK filename glyphs at {'/'.join(map(str, wanted))}px"]


def _prune_hangul_fonts(manifest, platform_id, root, max_font_tier):
    """(doomed paths, notes) for the Hangul bins."""
    if not os.path.isdir(os.path.join(root, "assets", "fonts", "cjk")):
        return [], []
    wanted = hangul_font_sizes_for(manifest, platform_id, max_font_tier)
    doomed = _prune_sized_bins(platform_id, os.path.join(root, str(hangul_fonts.BIN_DIR)),
                               {hangul_fonts.bin_name(px) for px in wanted}, "Hangul")
    return doomed, [f"keeping Hangul glyphs at {'/'.join(map(str, wanted))}px"]


def _prune_cjk_ui_fonts(manifest, platform_id, root, max_font_tier):
    """(doomed paths, notes) for the translation CJK bins of sizes no face draws at on
    this package's panels, in a build of @p max_font_tier. Raises when one that
    is drawn is not staged."""
    cjk_dir = os.path.join(root, "assets", "fonts", "cjk")
    if max_font_tier is None or not os.path.isdir(cjk_dir):
        return [], []
    sizes = _package_sizes(manifest, platform_id,
                           cjk_filename_fonts.drawable_sizes_by_tier(Path(REPO_ROOT), max_font_tier))
    needed = {b for _face, b, px in cjk_filename_fonts.face_rows(max_font_tier, Path(REPO_ROOT))
              if px in sizes}
    staged = {n for n in os.listdir(cjk_dir) if n.endswith(".bin")}
    missing = sorted(needed - staged)
    if missing:
        raise ManifestError(f"{platform_id}: CJK font(s) its panel draws are not staged: "
                            f"{', '.join(missing)}")
    doomed = sorted(staged - needed)
    return ([os.path.join(cjk_dir, n) for n in doomed],
            [f"dropped {len(doomed)} CJK font(s) no text on its panel uses"])


def splash_portrait_class(manifest, width, height):
    """The largest portrait canvas that fits a portrait panel, or None.

    The ladder above picks a landscape canvas from the narrow axis, which runs
    past the sides of a panel taller than it is wide.
    """
    if height <= width:
        return None
    classes = manifest["size_classes"]
    for name in classes["splash_portrait"]:
        if (classes["splash_composite_width"][name] <= width
                and classes["splash_composite_height"][name] <= height):
            return name
    return None


def splash_3d_class(manifest, width, height):
    """The full-screen canvas class a resolution takes: portrait when one fits."""
    return splash_portrait_class(manifest, width, height) or splash_class(manifest, width, height)


def has_2d_logo(manifest, class_name):
    """Whether that class has a 2D logo render, or falls back to scaling the PNG."""
    return class_name in manifest["size_classes"]["splash_2d_logo_classes"]


def printer_image_size(manifest, width):
    return _first_match(manifest["size_classes"]["printer_image"], width, 0, "size")


def candidate_panels(manifest, platform_id):
    """The panels this package can land on, as manifest-shaped entries.

    A fixed panel is its own only candidate. A variable panel that names
    `candidates` is one binary serving several known boards, so its package
    needs exactly what those boards need. A candidate is either another
    platform's id, which brings that platform's package hedges with it, or an
    inline panel for a board with no platform entry of its own. An empty list
    means the panel is unbounded: user-supplied hardware of any size.
    """
    entry = platform(manifest, platform_id)
    if has_fixed_panel(entry):
        return [entry]
    out = []
    for cand in entry.get("panel", {}).get("candidates", []):
        if isinstance(cand, str):
            resolved = platform(manifest, cand)
            name = cand
        else:
            resolved = {"panel": cand}
            name = cand.get("board", "inline panel")
        if not has_fixed_panel(resolved):
            raise ManifestError(f"{platform_id}: candidate {name!r} has no fixed panel")
        out.append(resolved)
    return out


def _union(lists):
    out = []
    for items in lists:
        for item in items:
            if item not in out:
                out.append(item)
    return out


def splash_3d_classes_for(manifest, platform_id):
    """Every 3D splash class a platform's package must contain.

    An empty list means "no restriction, generate all of them" - the right answer
    for a platform whose panel is not known until runtime.
    """
    per_panel = []
    for entry in candidate_panels(manifest, platform_id):
        classes = [splash_3d_class(manifest, *effective_resolution(entry))]
        per_panel.append(classes + entry.get("package", {}).get("extra_splash_3d_classes", []))
    return _union(per_panel)


def printer_image_sizes_for(manifest, platform_id):
    """Every prerendered printer tier a platform's package must contain.

    Empty for an unbounded panel, which keeps every tier.
    """
    per_panel = []
    for entry in candidate_panels(manifest, platform_id):
        size = printer_image_size(manifest, effective_resolution(entry)[0])
        per_panel.append([size] + entry.get("package", {}).get("extra_printer_image_sizes", []))
    return sorted(_union(per_panel))


def unshipped_patterns(manifest):
    """The globs of "unshipped_assets", relative to assets/."""
    return [p for p in manifest.get("unshipped_assets", {}) if p != "_comment"]


@functools.lru_cache(maxsize=None)
def _glob_regex(pattern):
    """An "unshipped_assets" glob as a regex, by the rules Gradle's exclude applies to
    the same string: * stays in one directory, **/ spans any."""
    parts = re.split(r"(\*\*/|\*)", pattern)
    return re.compile("".join({"**/": "(?:.*/)?", "*": "[^/]*"}.get(p, re.escape(p)) for p in parts))


def is_unshipped(manifest, rel_path):
    """Whether the asset at @p rel_path (relative to assets/) goes in no package."""
    return any(_glob_regex(p).fullmatch(rel_path) for p in unshipped_patterns(manifest))


def _unshipped_files(manifest, root):
    """Every staged file under @p root's assets/ that no package carries."""
    assets = os.path.join(root, "assets")
    paths = (os.path.join(d, n) for d, _dirs, names in os.walk(assets) for n in names)
    return sorted(p for p in paths
                  if is_unshipped(manifest, os.path.relpath(p, assets).replace(os.sep, "/")))


# The 3D logo the splash scales when no canvas fits the screen (splash_asset_choice.cpp).
SPLASH_3D_SOURCES = {"dark": "helixscreen-logo-3d-dark.png", "light": "helixscreen-logo-3d-light.png"}


def _unused_splash_sources(manifest, platform_id, root):
    """The staged 3D logo PNGs no candidate panel can fall back to: those of a mode in which
    every panel's own canvas is staged. A screen turned to portrait by hand then takes the
    flat logo, which always ships."""
    images = os.path.join(root, "assets", "images")
    classes = {splash_3d_class(manifest, *effective_resolution(entry))
               for entry in candidate_panels(manifest, platform_id)}
    if not classes:
        return []
    sources = (os.path.join(images, name) for mode, name in SPLASH_3D_SOURCES.items()
               if all(os.path.isfile(os.path.join(images, "prerendered", f"splash-3d-{mode}-{c}.bin"))
                      for c in classes))
    return [p for p in sources if os.path.isfile(p)]


def _kb(paths):
    return sum(os.path.getsize(x) for x in paths) // 1024


def _remove_all(paths, root):
    """Delete the files, then any directory they emptied."""
    for path in paths:
        os.remove(path)
    for path in sorted({os.path.dirname(p) for p in paths}, key=len, reverse=True):
        while os.path.isdir(path) and not os.listdir(path) and os.path.abspath(path) != os.path.abspath(root):
            os.rmdir(path)
            path = os.path.dirname(path)


def prune_assets(manifest, platform_id, root, dry_run=False, max_font_tier=None):  # noqa: C901
    """Remove staged assets the platform's panel can never ask for.

    Generating fewer classes is not enough on its own: a release copies whatever
    build/ happens to hold, so a tree left over from another platform's build
    ships with it. This is the step that actually bounds the payload.

    Returns (removed_paths, notes). Every platform loses the "unshipped_assets"; one
    whose panel is unbounded keeps every size class and its source PNGs.
    """
    entry = platform(manifest, platform_id)
    notes = []
    doomed = _unshipped_files(manifest, root)
    if doomed:
        notes.append(f"dropped {len(doomed)} file(s) the app never loads, {_kb(doomed)} KB")

    # Tracker music is playable only where the tracker player is compiled in.
    # This is asked of the PLATFORM, not of the host running the release, which
    # is the distinction the Makefile-flag version of this check could not make.
    if not entry.get("sound", {}).get("has_tracker", True):
        sounds = os.path.join(root, "assets", "sounds")
        if os.path.isdir(sounds):
            for dirpath, _dirnames, filenames in os.walk(sounds):
                doomed.extend(os.path.join(dirpath, n) for n in filenames)
            notes.append("dropped assets/sounds: no tracker player on this platform")

    for font_doomed, font_notes in (_prune_cjk_filename_fonts(manifest, platform_id, root, max_font_tier),
                                    _prune_hangul_fonts(manifest, platform_id, root, max_font_tier),
                                    _prune_cjk_ui_fonts(manifest, platform_id, root, max_font_tier)):
        doomed.extend(font_doomed)
        notes.extend(font_notes)

    keep_classes = splash_3d_classes_for(manifest, platform_id)
    keep_sizes = printer_image_sizes_for(manifest, platform_id)

    if not keep_sizes:
        # generate_cached_printer_image() reads the source PNG whenever the home
        # widget is larger than the biggest tier, which an unbounded panel can be.
        freed = _kb(doomed)
        if not dry_run:
            _remove_all(doomed, root)
        notes.append("panel is not known until runtime; keeping every size class and the "
                     "source PNGs the image cache reads above the largest render")
        notes.append(f"removed {len(doomed)} file(s), {freed} KB")
        return doomed, notes

    # Splash canvases and logos for classes this panel cannot select.
    splash_dir = os.path.join(root, "assets", "images", "prerendered")
    for name in sorted(os.listdir(splash_dir)) if os.path.isdir(splash_dir) else []:
        cls = None
        if name.startswith("splash-3d-") and name.endswith(".bin"):
            # splash-3d-<mode>-<class>.bin
            cls = name[len("splash-3d-"):-len(".bin")].split("-", 1)[-1]
        elif name.startswith("splash-logo-") and name.endswith(".bin"):
            cls = name[len("splash-logo-"):-len(".bin")]
        if cls is not None and cls not in keep_classes:
            doomed.append(os.path.join(splash_dir, name))

    splash_sources = _unused_splash_sources(manifest, platform_id, root)
    doomed.extend(splash_sources)
    if splash_sources:
        notes.append(f"dropped {len(splash_sources)} 3D logo source PNG(s); every panel has its canvas")

    # Printer art at sizes no candidate panel selects.
    printer_dir = os.path.join(root, "assets", "images", "printers")
    prerendered = os.path.join(printer_dir, "prerendered")
    have_bin = {size: set() for size in keep_sizes}
    for name in sorted(os.listdir(prerendered)) if os.path.isdir(prerendered) else []:
        if not name.endswith(".bin"):
            continue
        stem, _, size = name[:-len(".bin")].rpartition("-")
        if not size.isdigit():
            continue
        if int(size) in have_bin:
            have_bin[int(size)].add(stem)
        else:
            doomed.append(os.path.join(prerendered, name))

    # Source PNGs are a fallback for a printer with no render. Dropping them is
    # only safe where every one of them has a render at every size being kept;
    # otherwise that printer would silently degrade to the generic image.
    sizes_text = "/".join(str(s) for s in keep_sizes) + "px"
    pngs = []
    if os.path.isdir(printer_dir):
        pngs = [n for n in sorted(os.listdir(printer_dir)) if n.endswith(".png")]
    uncovered = [n for n in pngs
                 if any(n[:-len(".png")] not in stems for stems in have_bin.values())]
    if pngs and not uncovered:
        doomed.extend(os.path.join(printer_dir, n) for n in pngs)
        notes.append(f"dropped {len(pngs)} source PNG(s); every one has a {sizes_text} render")
    elif uncovered:
        notes.append(
            f"kept source PNGs: {len(uncovered)} printer(s) lack a {sizes_text} render "
            f"({', '.join(uncovered[:3])}{'...' if len(uncovered) > 3 else ''})")

    notes.insert(0, f"keeping splash {sorted(keep_classes)} and {sizes_text} printer art")
    freed = _kb(doomed)
    if not dry_run:
        _remove_all(doomed, root)
    notes.append(f"removed {len(doomed)} file(s), {freed} KB")
    return doomed, notes


def composite_height(manifest, class_name):
    return manifest["size_classes"]["splash_composite_height"].get(class_name, 0)


def _cmd_splash_3d_sizes(manifest, args):
    print(" ".join(splash_3d_classes_for(manifest, args[0])))


def _cmd_splash_2d_size(manifest, args):
    entry = platform(manifest, args[0])
    if not has_fixed_panel(entry):
        print("")
        return
    cls = splash_class(manifest, *effective_resolution(entry))
    print(cls if has_2d_logo(manifest, cls) else "")


def _cmd_printer_image_size(manifest, args):
    entry = platform(manifest, args[0])
    if not has_fixed_panel(entry):
        print("")
        return
    print(printer_image_size(manifest, effective_resolution(entry)[0]))


def _cmd_effective_resolution(manifest, args):
    entry = platform(manifest, args[0])
    if not has_fixed_panel(entry):
        print("")
        return
    print("%dx%d" % effective_resolution(entry))


def _cmd_prune_assets(manifest, args):
    platform_id, root = args[:2]
    max_font_tier = None
    if len(args) == 3:
        if not args[2].isdigit():
            raise ManifestError(f"max font tier {args[2]!r} is not a tier number")
        max_font_tier = int(args[2])
    if not os.path.isdir(root):
        raise ManifestError(f"staged release root {root!r} does not exist")
    _removed, notes = prune_assets(manifest, platform_id, root, max_font_tier=max_font_tier)
    for note in notes:
        print(f"  {note}")


def _cmd_list(manifest, args):
    for pid in sorted(manifest["platforms"]):
        print(pid)


def _cmd_get(manifest, args):
    """Dotted lookup into one platform's entry: `get k2 storage.root`."""
    node = platform(manifest, args[0])
    for part in args[1].split("."):
        if not isinstance(node, dict) or part not in node:
            print("")
            return
        node = node[part]
    if isinstance(node, list):
        print(" ".join(str(x) for x in node))
    elif isinstance(node, bool):
        print("true" if node else "false")
    elif node is None:
        print("")
    else:
        print(node)


COMMANDS = {
    "splash-3d-sizes": (_cmd_splash_3d_sizes, 1),
    "splash-2d-size": (_cmd_splash_2d_size, 1),
    "printer-image-size": (_cmd_printer_image_size, 1),
    "effective-resolution": (_cmd_effective_resolution, 1),
    "prune-assets": (_cmd_prune_assets, (2, 3)),
    "list": (_cmd_list, 0),
    "get": (_cmd_get, 2),
}


def main(argv):
    if len(argv) < 2 or argv[1] not in COMMANDS:
        print(__doc__, file=sys.stderr)
        print("commands: " + ", ".join(sorted(COMMANDS)), file=sys.stderr)
        return 2
    handler, argc = COMMANDS[argv[1]]
    args = argv[2:]
    if len(args) not in (argc if isinstance(argc, tuple) else (argc,)):
        print(f"{argv[1]} takes {argc} argument(s), got {len(args)}", file=sys.stderr)
        return 2
    try:
        handler(load(), args)
    except (ManifestError, cjk_filename_fonts.FilenameFontError) as e:
        print(f"platform_manifest: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
