#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""How big each platform's package is, what grew, and whether that is allowed
(prestonbrown/helixscreen#2464).

  package_size.py files [--android] [--out F]   the packages without their compiled half
  package_size.py program NAME BINARY [--local] [--out F]
                                                the program's code and data (text+data)
  package_size.py release PATH...               the finished packages, before publishing
  package_size.py lower [PATH...]               lower every ceiling to what is measured now
  package_size.py record F                      keep F's numbers on HEAD and push them
  package_size.py trend [-n 20] [ROW...]        the kept numbers, newest first

WHAT IS MEASURED

`files` runs `make package-files`, which is release-package itself (mk/cross.mk) with the
compiled half left out, and reads each zip's directory: an entry costs its compressed bytes
plus its headers, so the sum is the zip. --android adds the tree Gradle staged for the APK
(android/app/src/main/assets, written by its genPackagingManifest task). `release` reads
the real zips, APKs and AAB the same way.

THE LIMITS (scripts/package_size_limits.tsv)

Growth, against the kept numbers of main's last green run:
over growth/warn_kb it is reported, over growth/fail_kb it fails unless a commit since
then says why and how much on a `Package-size: +<n> KB, <reason>` line (growth_gate.py). The
ESP32 image gate's `Size:` line is another one and allows nothing here.
Ceilings, per package: nothing passes one. Only Preston raises a row: the commit that does
carries `Package-size-ceiling: approved by Preston, <reason>`. A row far above what it limits is
reported so that it gets lowered.

`lower` does that for every row in one go, to the measured size plus ceiling/margin_kb, and
never raises one: files/ rows from this tree, program/ rows from the newest kept number, and
package/ rows from the finished packages named, else by what their files/ row lost.

THE KEPT NUMBERS

git notes in refs/notes/package-size, one "<row> <bytes>" line per number on the commit of
main they were measured on. They are the baseline and the trend, need no artifact that
expires, and `git fetch origin refs/notes/package-size:refs/notes/package-size` brings all
of them. `program --local` keeps its numbers in refs/notes/package-size-local, never
pushed: another machine's compiler or shared libraries give another size.

On GitHub a run without a baseline fails, since it would keep whatever it measured. The first
run ever passes with --first-run, which the workflows add while the repository variable
GROWTH_GATE_FIRST_RUN is true.

Exit 0 within the limits, 1 over one, 2 when something cannot be measured.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import growth_gate as gg  # noqa: E402
from growth_gate import CannotMeasure, git  # noqa: E402

LIMITS = "scripts/package_size_limits.tsv"
NOTES = "refs/notes/package-size"
LOCAL_NOTES = "refs/notes/package-size-local"
ROOT = gg.ROOT
STAGED = ROOT / "build/package-size"
ANDROID_STAGED = ROOT / "android/app/src/main/assets"
KEY = "Package-size"
KB = 1024
SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHT_NOBITS = 8
LISTED = 10

# First match names the part of a package a file belongs to.
PARTS = (
    ("program", re.compile(r"bin/(?!.*\.sh$)|lib/|.*\.dex$")),
    ("unit pictures", re.compile(r"assets/images/units/")),
    ("printer pictures", re.compile(r"assets/images/printers/")),
    ("other pictures", re.compile(r"assets/images/")),
    ("fonts", re.compile(r"assets/fonts/")),
    ("sounds", re.compile(r"assets/(config/)?sounds/")),
    ("screens and translations", re.compile(r"ui_xml/")),
    ("Moonraker plugin", re.compile(r"moonraker-plugin/")),
    ("scripts", re.compile(r"scripts/|bin/|install\.sh$")),
    ("other files", re.compile(r"")),
)
# What aapt stores uncompressed in an APK, of the kinds HelixScreen ships.
APK_STORED = (".png", ".jpg", ".gif", ".wav", ".mp3", ".ogg")
# What the pre-rendered pictures are made from (mk/images.mk).
IMAGE_INPUTS = ("assets/images", "assets/config/platforms.json", "mk/images.mk",
                "scripts/regen_images.sh", "scripts/regen_printer_images.sh",
                "scripts/regen_placeholder_images.sh", "scripts/gen_splash_3d.py",
                "scripts/platform_manifest.py", "scripts/LVGLImage.py",
                "scripts/lib/lvgl_image_lib.sh", "scripts/palette_png.py")


def mb(n: float) -> str:
    return f"{n / KB / KB:.1f} MB" if abs(n) >= KB * KB else f"{n / KB:.0f} KB"


# measuring

def part_of(path: str) -> str:
    return next(name for name, rx in PARTS if rx.match(path))


def zip_files(path: Path) -> dict[str, int]:
    """{path in the package: bytes it takes}, folders included, summing to the file's size."""
    out = {}
    with zipfile.ZipFile(path) as z:
        for i in z.infolist():
            # An APK or AAB keeps the tree a zip has at its root under assets/.
            name = re.sub(r"^(base/)?(assets/(?=(assets|ui_xml|config|licenses)/)|(?=lib/))", "",
                          i.filename)
            headers = 76 + 2 * len(i.filename.encode()) + len(i.extra)
            out[name] = out.get(name, 0) + i.compress_size + headers
    out["(zip layout)"] = path.stat().st_size - sum(out.values())
    return out


def apk_tree_files(tree: Path) -> dict[str, int]:
    """The same for the tree Gradle stages, compressed as the APK compresses it."""
    if not (tree / "MANIFEST.txt").is_file():
        raise CannotMeasure(f"{tree} is not staged: cd android && ./gradlew genPackagingManifest")
    out = {}
    for f in tree.rglob("*"):
        if f.is_file():
            data, name = f.read_bytes(), str(f.relative_to(tree))
            stored = f.suffix.lower() in APK_STORED
            out[name] = (len(data) if stored else len(zlib.compress(data))) + 76 + 2 * len(name)
    return out


def text_data_bytes(binary: str) -> int:
    """text + data as `size` (Berkeley format) counts them, read from the ELF section headers.

    Every allocated section that is not writable is text (code and read-only data); every
    allocated, writable section with file contents is data; .bss and other NOBITS sections
    are neither. Parsing the headers here reads a MIPS or ARM binary on any host, where the
    host's `size` may not know the target.
    """
    with open(binary, "rb") as fh:
        ident = fh.read(16)
        if ident[:4] != b"\x7fELF":
            raise ValueError(f"{binary}: not an ELF file")
        is64 = ident[4] == 2
        end = "<" if ident[5] == 1 else ">"
        if is64:
            fh.seek(0x28)
            shoff, = struct.unpack(end + "Q", fh.read(8))
            fh.seek(0x3A)
        else:
            fh.seek(0x20)
            shoff, = struct.unpack(end + "I", fh.read(4))
            fh.seek(0x2E)
        shentsize, shnum = struct.unpack(end + "HH", fh.read(4))
        total = 0
        for i in range(shnum):
            fh.seek(shoff + i * shentsize)
            raw = fh.read(shentsize)
            if is64:
                _, sh_type, flags, _, _, size = struct.unpack(end + "IIQQQQ", raw[:40])
            else:
                _, sh_type, flags, _, _, size = struct.unpack(end + "IIIIII", raw[:24])
            if not flags & SHF_ALLOC:
                continue
            if flags & SHF_WRITE and sh_type == SHT_NOBITS:
                continue
            total += size
    return total


def generate_images() -> None:
    """Pre-render the pictures into build/assets, as the release does, or copy them from
    the machine's cache when their inputs have been rendered before."""
    digest = hashlib.sha256()
    for top in IMAGE_INPUTS:
        p = ROOT / top
        for f in sorted(p.rglob("*")) if p.is_dir() else [p]:
            if f.is_file() and "units" not in f.parts:
                digest.update(f"{f.relative_to(ROOT)}\0".encode() + f.read_bytes())
    cache = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / \
        "helixscreen/package-images"
    kept, target = cache / digest.hexdigest()[:16], ROOT / "build/assets/images"
    if not kept.is_dir():
        make("clean-all-images")
        make("gen-all-images")
        fresh = cache / f"new-{os.getpid()}"
        shutil.copytree(target, fresh)
        for old in cache.iterdir():
            if old != fresh and not old.name.startswith("new-"):
                shutil.rmtree(old, ignore_errors=True)
        try:
            fresh.rename(kept)
        except OSError:
            shutil.rmtree(fresh)
        return
    shutil.rmtree(target, ignore_errors=True)
    shutil.copytree(kept, target)


def make(*args: str) -> None:
    r = subprocess.run([os.environ.get("MAKE") or "make", "--no-print-directory",
                        f"-j{os.cpu_count()}", *args], cwd=ROOT, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        raise CannotMeasure(f"make {' '.join(args)} failed:\n{r.stdout[-3000:]}")


# the verdict

class SizeJudge(gg.Judge):
    """growth_gate's verdict, on bytes against limits kept in KB."""

    def __init__(self, base: str):
        super().__init__(LIMITS, (KEY,), base)

    def bytes_of(self, row: str) -> int:
        return self.of(row) * KB

    def ceilings(self, sizes: dict[str, int]) -> None:
        """Every {limits row: size} against its ceiling."""
        over = []
        for row, size in sizes.items():
            if size > self.bytes_of(row):
                over.append(f"    {row}: {size / KB / KB:.2f} MB, at most "
                            f"{self.bytes_of(row) / KB / KB:.2f} MB")
            else:
                self.loose(row, size)
        if over:
            self.fail(f"Over the ceiling in {LIMITS}:\n" + "\n".join(over) +
                      f"\n  A {KEY}: line does not pass a ceiling. Make it smaller. Only Preston "
                      "raises a row:\n  ask, never edit it on your own.")

    def loose(self, row: str, size: int) -> None:
        most = self.bytes_of(row)
        if most - size > self.bytes_of("ceiling/loose_kb"):
            print(f"! {row} is loose: {mb(most - size)} of room in {LIMITS}. Lower it, so the "
                  "room does not fill up again: scripts/package_size.py lower")

    def growth(self, most: int, detail: str, advice: str) -> None:
        """`most`: the largest growth of any package, or the program's."""
        fail, warn = self.bytes_of("growth/fail_kb"), self.bytes_of("growth/warn_kb")
        if most <= warn:
            return
        if most <= fail:
            print(f"! {detail}\n  Over {mb(warn)} is worth a look; over {mb(fail)} fails.")
            return
        allowed, lines = self.allowed(KEY, "KB")
        if most <= allowed * KB:
            print(f"→ {detail}\n  Over {mb(fail)}, allowed: {'; '.join(lines)}")
        else:
            self.fail(f"{detail}\n  The limit for one landing is {mb(fail)}. What to do:\n{advice}\n"
                      "    - If it is worth its size, say so in a commit of this batch, with this line:\n"
                      f"    {self.ask(KEY, most / KB, 'KB')}\n{self.landings()}")


def growing_files(now: dict[str, dict[str, int]], base: str, grown: set[str]) -> list[str]:
    """The files behind the growth, largest first: changed since `base` and in a package,
    or, when none is (a packaging rule changed), the largest in the parts that grew."""
    where: dict[str, list[str]] = defaultdict(list)
    size: Counter = Counter()
    for pkg, files in now.items():
        for path, n in files.items():
            where[path].append(pkg)
            size[path] = max(size[path], n)
    rows = []
    # --no-renames: a file moved into a shipped folder is new to the package.
    for line in git("diff", "--raw", "--no-renames", "--abbrev=40", base, "--").splitlines():
        meta, path = line.split("\t", 1)
        if path in where:
            old = meta.split()[2]
            was = int(git("cat-file", "-s", old)) if set(old) != {"0"} else 0
            raw = (ROOT / path).stat().st_size
            # The old copy is taken to compress as well as the new one does.
            grew = size[path] - (size[path] * was // raw if raw else 0)
            rows.append((grew, path, "new" if not was else "bigger"))
    rows = [r for r in rows if r[0] > KB]
    if not rows:
        rows = [(n, p, "in the part that grew") for p, n in size.items() if part_of(p) in grown]
    out = []
    for n, path, kind in sorted(rows, reverse=True)[:LISTED]:
        pkgs = "every package" if len(where[path]) == len(now) else ", ".join(sorted(where[path]))
        out.append(f"    {mb(n):>8}  {path}  ({kind}; {pkgs})")
    return out


FILES_ADVICE = """    - Make it smaller: fewer or smaller pictures, one shared file instead of near-copies.
    - Ship it only where it is used: `prune-assets` in scripts/platform_manifest.py drops
      files a platform never shows."""
PROGRAM_ADVICE = """    - Find it: compare `nm -CS --size-sort` of this program and of main's."""


def package_files(android: bool) -> dict[str, dict[str, int]]:
    """{platform: {path: bytes}} of this tree's packages without their program."""
    generate_images()
    make("installer", "translation-packs")
    make("package-files")
    now = {p.parent.name: zip_files(p) for p in sorted(STAGED.glob("*/helixscreen-*.zip"))}
    if android:
        now["android"] = apk_tree_files(ANDROID_STAGED)
    return now


def cmd_files(args) -> int:
    now = package_files(args.android)
    missing = [row for row in gg.limits(LIMITS) if row.startswith("files/")
               and not now.get(row[6:]) and (args.android or row != "files/android")]
    if missing:
        raise CannotMeasure(f"no package to measure for {', '.join(missing)} ({LIMITS} has "
                            f"the rows, {STAGED.relative_to(ROOT)} has no zip)")
    rows: dict[str, int] = {}
    for pkg, files in now.items():
        rows[f"files/{pkg}"] = sum(files.values())
        for path, n in files.items():
            key = f"files/{pkg}/{part_of(path)}"
            rows[key] = rows.get(key, 0) + n

    gg.fetch_notes(NOTES, args.first_run)
    base, was = gg.baseline(NOTES, "files/")
    judge = SizeJudge(base)
    print("Package files, without the program" +
          (f", against main at {base[:10]}:" if base else ":"))
    most, grown = 0, set()
    for pkg in now:
        total = rows[f"files/{pkg}"]
        old = was.get(f"files/{pkg}")
        parts = []
        for name, _ in PARTS:
            key = f"files/{pkg}/{name}"
            d = rows.get(key, 0) - was.get(key, 0)
            if old is not None and abs(d) >= KB:
                parts.append(f"{name} {'+' if d > 0 else '-'}{mb(abs(d))}")
                if d > 0:
                    grown.add(name)
        delta = total - old if old is not None else 0
        most = max(most, delta)
        print(f"  {pkg:14s} {total / KB / KB:7.2f} MB of {judge.bytes_of(f'files/{pkg}') / KB / KB:.2f}"
              + (f"  {delta / KB:+8.0f} KB  {', '.join(parts)}" if old is not None else ""))
    if not args.android:
        print("  android        not staged here: GitHub's Package Size run measures it")
    if not base:
        gg.no_baseline(args.first_run, "files/")
    elif most > judge.bytes_of("growth/warn_kb"):
        files = growing_files(now, base, grown)
        judge.growth(most, f"The packages grew by up to {mb(most)} since main at {base[:10]}. "
                     "Largest files behind it:\n" + "\n".join(files), FILES_ADVICE)
    judge.ceilings({f"files/{pkg}": rows[f"files/{pkg}"] for pkg in now})
    return finish(judge, rows, args.out)


def cmd_program(args) -> int:
    try:
        size = text_data_bytes(args.binary)
    except (OSError, ValueError) as e:
        raise CannotMeasure(str(e)) from e
    row, ref = f"program/{args.name}", NOTES
    if args.local:
        ref = LOCAL_NOTES
        # Numbers of two compilers, or of two sets of shared libraries (a library this machine
        # lacks is built in instead), are not compared: the program names both.
        made = subprocess.run(["readelf", "-d", "-p", ".comment", args.binary],
                              capture_output=True, text=True).stdout
        kept = " ".join([row, *sorted(set(re.findall(r"\][ \t]+(\S.*)", made))),
                         *sorted(re.findall(r"\(NEEDED\).*\[(.+)\]", made))])
    else:
        gg.fetch_notes(NOTES, args.first_run)
        kept = row
    base, was = gg.baseline(ref, kept)
    judge = SizeJudge(base)
    print(f"Program {args.name}: {size / KB / KB:.2f} MB of code and data, at most "
          f"{judge.bytes_of(row) / KB / KB:.2f} MB")
    if base:
        delta = size - was[kept]
        print(f"  {delta / KB:+.0f} KB since {base[:10]}")
        judge.growth(delta, f"The program grew by {mb(delta)} since {base[:10]}, on every "
                     "platform.", PROGRAM_ADVICE)
    else:
        gg.no_baseline(args.first_run, row)
    judge.ceilings({row: size})
    # Only a passing number is kept, or a rerun would be judged against the failure.
    if args.local and not judge.failed and gg.tree_clean():
        gg.write_note(ref, "HEAD", {kept: size})
    return finish(judge, {kept: size}, args.out)


def finish(judge: gg.Judge, rows: dict[str, int], out: str | None) -> int:
    if out:
        Path(out).write_text(f"{gg.git('rev-parse', 'HEAD').strip()}\n"
                             + "".join(f"{k} {v}\n" for k, v in rows.items()))
    print("Package size: " + ("FAIL" if judge.failed else "within the limits"))
    return 1 if judge.failed else 0


def package_name(path: Path) -> str:
    """The limits row a published file answers to, or "" for one another gate judges."""
    m = re.fullmatch(r"helixscreen-(.+?)(-v\d.*)?\.(zip|apk|aab)", path.name)
    if not m or m[1].startswith("esp32-"):
        return ""
    # The K1 and AD5X names carry the unified MIPS package (release-post-mips).
    name = {"k1": "mips", "ad5x": "mips"}.get(m[1], m[1])
    return f"{name}-bundle" if m[3] == "aab" else name


def cmd_release(args) -> int:
    found = []
    for p in map(Path, args.path):
        found += sorted(f for f in p.iterdir() if package_name(f)) if p.is_dir() else [p]
    if not found:
        raise CannotMeasure(f"no package in {' '.join(args.path)}")
    judge, sizes = SizeJudge("HEAD"), {}
    print("Packages about to be published:")
    for f in found:
        row, size = f"package/{package_name(f)}", f.stat().st_size
        print(f"  {f.name:52s} {size / KB / KB:7.2f} MB of {judge.bytes_of(row) / KB / KB:.2f}")
        parts: Counter = Counter()
        for path, n in zip_files(f).items():
            parts[part_of(path)] += n
        print("      " + ", ".join(f"{k} {mb(n)}" for k, n in parts.most_common() if n >= KB))
        sizes[row] = size
    judge.ceilings(sizes)
    return finish(judge, {}, None)


def cmd_lower(args) -> int:
    android = bool(os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT"))
    if android:
        r = subprocess.run(["./gradlew", "--no-daemon", "-q", "genPackagingManifest"],
                           cwd=ROOT / "android", capture_output=True, text=True)
        if r.returncode:
            raise CannotMeasure(f"gradlew genPackagingManifest failed:\n{r.stderr[-3000:]}")
    else:
        print("! ANDROID_HOME is not set: Android's files are not measured, its rows stay")
    was = gg.limits(LIMITS)
    size = {f"files/{pkg}": sum(files.values()) for pkg, files in package_files(android).items()}
    gg.fetch_notes(NOTES, missing_ok=True)
    for row in (r for r in was if r.startswith("program/")):
        for ref in (NOTES, LOCAL_NOTES):
            kept = [n for c in gg.noted(ref)[:1] for k, n in gg.read_note(ref, c).items()
                    if k.split(" ")[0] == row]
            if kept:
                size[row] = max(kept)
    for f in (f for p in map(Path, args.path) for f in (p.iterdir() if p.is_dir() else [p])):
        if package_name(f):
            size[f"package/{package_name(f)}"] = f.stat().st_size

    margin, now = was["ceiling/margin_kb"], dict(was)
    for row, n in size.items():
        if row in was:
            now[row] = min(was[row], -(-n // KB) + margin)
    for row in was:
        # A package with no finished file to measure loses what its files lost.
        files = "files/" + ("android" if row.startswith("package/android-") else row[8:])
        if row.startswith("package/") and row not in size:
            now[row] -= was.get(files, 0) - now.get(files, 0)
    text = (ROOT / LIMITS).read_text()
    for row, value in now.items():
        how = "measured" if row in size else "by its files" if row.startswith("package/") else ""
        if value != was[row]:
            text = text.replace(f"\n{row}\t{was[row]}\n", f"\n{row}\t{value}\n")
        if "/" in row and row.split("/")[0] in ("files", "program", "package"):
            print(f"  {row:26s} {was[row]:7d} {value - was[row]:+7d} KB  {how or 'no number yet'}")
    (ROOT / LIMITS).write_text(text)
    print(f"{LIMITS}: {sum(now[r] != was[r] for r in was)} row(s) lowered, none raised")
    return 0


def cmd_record(args) -> int:
    commit, *lines = Path(args.file).read_text().splitlines()
    gg.same_commit(commit)
    rows = {k: int(v) for k, _, v in (line.rpartition(" ") for line in lines)}
    gg.push_notes(NOTES, rows)
    return 0


def cmd_trend(args) -> int:
    gg.fetch_notes(NOTES, missing_ok=True)
    cols = args.row or ["files/pi", "files/mips", "files/cc1", "files/android", "program/ubuntu"]
    print("  ".join(["commit    ", "date      ", *cols]) + "   (MB)")
    for commit in gg.noted(NOTES)[:args.n]:
        rows = gg.read_note(NOTES, commit)
        print("  ".join([commit[:10], git("show", "-s", "--format=%cs", commit).strip(),
                         *(f"{rows[c] / KB / KB:.2f}".rjust(len(c)) if c in rows else
                           "-".rjust(len(c)) for c in cols)]))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("files")
    p.add_argument("--android", action="store_true", help="judge the tree Gradle staged too")
    p.add_argument("--first-run", action="store_true", help="on GitHub: main has no number yet")
    p.add_argument("--out", help="write the numbers here, for `record`")
    p.set_defaults(run=cmd_files)
    p = sub.add_parser("program")
    p.add_argument("name")
    p.add_argument("binary")
    p.add_argument("--local", action="store_true", help="compare with this machine's own numbers")
    p.add_argument("--first-run", action="store_true", help="on GitHub: main has no number yet")
    p.add_argument("--out", help="write the number here, for `record`")
    p.set_defaults(run=cmd_program)
    p = sub.add_parser("release")
    p.add_argument("path", nargs="+", help="a package, or a folder of them")
    p.set_defaults(run=cmd_release)
    p = sub.add_parser("lower")
    p.add_argument("path", nargs="*", help="finished packages, or folders of them, to measure too")
    p.set_defaults(run=cmd_lower)
    p = sub.add_parser("record")
    p.add_argument("file")
    p.set_defaults(run=cmd_record)
    p = sub.add_parser("trend")
    p.add_argument("-n", type=int, default=20)
    p.add_argument("row", nargs="*", help="files/<platform>[/<part>] or program/<name>")
    p.set_defaults(run=cmd_trend)
    args = ap.parse_args()
    try:
        return args.run(args)
    except CannotMeasure as e:
        print(f"✗ package_size: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
