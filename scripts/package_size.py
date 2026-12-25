#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""How big each platform's package is, what grew, and whether that is allowed
(prestonbrown/helixscreen#2464).

  package_size.py files [--android] [--out F]   the packages without their compiled half
  package_size.py program NAME BINARY [--local] [--out F]
                                                the program's code and data (text+data)
  package_size.py release PATH...               the finished packages, before publishing
  package_size.py record F                      keep F's numbers on HEAD and push them
  package_size.py trend [-n 20] [ROW...]        the kept numbers, newest first

WHAT IS MEASURED

`files` runs `make package-files`, which is release-package itself (mk/cross.mk) with the
compiled half left out, and reads each zip's directory: an entry costs its compressed bytes
plus its headers, so the sum is the zip. --android adds the tree Gradle staged for the APK
(android/app/src/main/assets, written by its genPackagingManifest task). `release` reads
the real zips, APKs and AAB the same way.

THE LIMITS (scripts/package_size_limits.tsv)

Growth, against HEAD's newest ancestor with kept numbers (main's last green run):
over growth/warn_kb it is reported, over growth/fail_kb it fails unless a commit since
then says why on a `Size: <reason>` line. The ESP32 image gate reads the same line.
Ceilings, per package: nothing passes one. Only Preston raises a row: the commit that does
carries `Size-ceiling: approved by Preston, <reason>`. A row far above what it limits is
reported so that it gets lowered.

THE KEPT NUMBERS

git notes in refs/notes/package-size, one "<row> <bytes>" line per number on the commit of
main they were measured on. They are the baseline and the trend, need no artifact that
expires, and `git fetch origin refs/notes/package-size:refs/notes/package-size` brings all
of them. `program --local` keeps its numbers in refs/notes/package-size-local, never
pushed: another machine's compiler gives another size.

Exit 0 within the limits, 1 over one, 2 when something cannot be measured.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile
import zlib
from collections import Counter, defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from linux_perf_check import text_data_bytes  # noqa: E402

LIMITS = "scripts/package_size_limits.tsv"
NOTES = "refs/notes/package-size"
LOCAL_NOTES = "refs/notes/package-size-local"
STAGED = ROOT / "build/package-size"
ANDROID_STAGED = ROOT / "android/app/src/main/assets"
KB = 1024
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
                "scripts/lib/lvgl_image_lib.sh")
SIZE_LINE = re.compile(r"^Size:[ \t]*(\S.*)$", re.M)
APPROVED_LINE = re.compile(r"^Size-ceiling:[ \t]*(approved by Preston, *\S.*)$", re.M)


class CannotMeasure(Exception):
    pass


def git(*args: str, check: bool = True, stdin: str | None = None) -> str:
    r = subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, input=stdin,
                       errors="replace")
    if check and r.returncode:
        raise CannotMeasure(f"git {' '.join(args)}: {r.stderr.strip()}")
    return r.stdout if r.returncode == 0 else ""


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


# the kept numbers

def read_note(ref: str, commit: str) -> dict[str, int]:
    text = git("notes", "--ref", ref, "show", commit, check=False)
    return {m[1]: int(m[2]) for m in re.finditer(r"^(\S.*) (\d+)$", text, re.M)}


def write_note(ref: str, commit: str, rows: dict[str, int]) -> None:
    rows = {**read_note(ref, commit), **rows}
    git("notes", "--ref", ref, "add", "-f", "-F", "-", commit,
        stdin="".join(f"{k} {v}\n" for k, v in sorted(rows.items())))


def fetch_notes() -> None:
    env = {**os.environ, "GIT_TERMINAL_PROMPT": "0", "GIT_SSH_COMMAND": "ssh -oBatchMode=yes"}
    try:
        r = subprocess.run(["git", "fetch", "--no-tags", "-q", "origin", f"+{NOTES}:{NOTES}"],
                           cwd=ROOT, env=env, capture_output=True, text=True, timeout=60)
        if not r.returncode or "couldn't find remote ref" in r.stderr:
            return
        why = r.stderr.strip()
    except subprocess.TimeoutExpired:
        why = "no answer in 60 s"
    print(f"! could not fetch {NOTES} ({why}); judging against the numbers already here")


def noted(ref: str) -> list[str]:
    """HEAD's ancestors that have kept numbers, newest first."""
    have = {line.split()[1] for line in git("notes", "--ref", ref, "list", check=False).splitlines()}
    return [c for c in git("rev-list", "HEAD").splitlines() if c in have] if have else []


def baseline(ref: str, row: str) -> tuple[str, dict[str, int]]:
    """HEAD or its newest ancestor whose numbers hold a row starting with `row`."""
    for commit in noted(ref):
        rows = read_note(ref, commit)
        if any(k.startswith(row) for k in rows):
            return commit, rows
    return "", {}


# the verdict

def limits(text: str) -> dict[str, int]:
    out = {}
    for line in text.splitlines():
        if line.strip() and not line.startswith("#"):
            name, _, value = line.partition("\t")
            if not value.strip().isdigit():
                raise CannotMeasure(f"{LIMITS}: row '{name}' is not a whole number: '{value}'")
            out[name] = int(value)
    return out


class Judge:
    """The limits, and every commit message since `base` that may answer for them."""

    def __init__(self, base: str):
        self.failed = False
        self.limit = limits((ROOT / LIMITS).read_text())
        since = base or git("merge-base", "origin/main", "HEAD", check=False).strip()
        said = git("log", "--format=%B", f"{since}..HEAD") if since else ""
        self.reasons = SIZE_LINE.findall(said)
        approved = APPROVED_LINE.findall(said)
        was = limits(git("show", f"{since}:{LIMITS}", check=False)) if since else {}
        for row, value in self.limit.items():
            if value <= was.get(row, value):
                continue
            if approved:
                print(f"→ {row} raised {was[row]} to {value} KB: {'; '.join(approved)}")
            else:
                self.fail(f"{LIMITS} raises {row} from {was[row]} to {value} KB without a "
                          "'Size-ceiling: approved by Preston, <reason>' line in a commit.")

    def fail(self, text: str) -> None:
        self.failed = True
        print(f"✗ {text}")

    def of(self, row: str) -> int:
        if row not in self.limit:
            raise CannotMeasure(f"{LIMITS} has no '{row}' row: every package needs a ceiling")
        return self.limit[row] * KB

    def ceilings(self, sizes: dict[str, int]) -> None:
        """Every {limits row: size} against its ceiling."""
        over = []
        for row, size in sizes.items():
            if size > self.of(row):
                over.append(f"    {row}: {size / KB / KB:.2f} MB, at most "
                            f"{self.of(row) / KB / KB:.2f} MB")
            else:
                self.loose(row, size)
        if over:
            self.fail(f"Over the ceiling in {LIMITS}:\n" + "\n".join(over) +
                      "\n  A Size: line does not pass a ceiling. Make it smaller. Only Preston "
                      "raises a row:\n  ask, never edit it on your own.")

    def loose(self, row: str, size: int) -> None:
        most = self.of(row)
        if most - size > self.of("ceiling/loose_kb"):
            print(f"! {row} is loose: {mb(most - size)} of room in {LIMITS}. Lower the "
                  f"row to {(size + self.of('ceiling/margin_kb')) // KB} so the room does not "
                  "fill up again.")

    def growth(self, most: int, detail: str, advice: str) -> None:
        """`most`: the largest growth of any package, or the program's."""
        fail, warn = self.of("growth/fail_kb"), self.of("growth/warn_kb")
        if most <= warn:
            return
        if most <= fail:
            print(f"! {detail}\n  Over {mb(warn)} is worth a look; over {mb(fail)} fails.")
        elif self.reasons:
            print(f"→ {detail}\n  Over {mb(fail)}, allowed: {'; '.join(self.reasons)}")
        else:
            self.fail(f"{detail}\n  The limit for one landing is {mb(fail)}. What to do:\n{advice}")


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
      files a platform never shows.
    - If it is worth its size, say why in a commit of this batch: `Size: <reason>`."""
PROGRAM_ADVICE = """    - Find it: compare `nm -CS --size-sort` of this program and of main's.
    - If it is worth its size, say why in a commit of this batch: `Size: <reason>`."""


def cmd_files(args) -> int:
    generate_images()
    make("installer", "translation-packs")
    make("package-files")
    now = {p.parent.name: zip_files(p) for p in sorted(STAGED.glob("*/helixscreen-*.zip"))}
    if args.android:
        now["android"] = apk_tree_files(ANDROID_STAGED)
    rows: dict[str, int] = {}
    for pkg, files in now.items():
        rows[f"files/{pkg}"] = sum(files.values())
        for path, n in files.items():
            key = f"files/{pkg}/{part_of(path)}"
            rows[key] = rows.get(key, 0) + n

    fetch_notes()
    base, was = baseline(NOTES, "files/")
    judge = Judge(base)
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
        print(f"  {pkg:14s} {total / KB / KB:7.2f} MB of {judge.of(f'files/{pkg}') / KB / KB:.2f}"
              + (f"  {delta / KB:+8.0f} KB  {', '.join(parts)}" if old is not None else ""))
    if not args.android:
        print("  android        not staged here: GitHub's Package Size run measures it")
    if not base:
        print("! no kept numbers for an ancestor of HEAD: growth is not judged, only the ceilings")
    elif most > judge.of("growth/warn_kb"):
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
        # Numbers of two compilers are not compared: the program names the ones that made it.
        made = subprocess.run(["readelf", "-p", ".comment", args.binary], capture_output=True,
                              text=True).stdout
        kept = " ".join([row, *sorted(set(re.findall(r"\]\s+(\S.*)", made)))])
    else:
        fetch_notes()
        kept = row
    base, was = baseline(ref, kept)
    judge = Judge(base)
    print(f"Program {args.name}: {size / KB / KB:.2f} MB of code and data, at most "
          f"{judge.of(row) / KB / KB:.2f} MB")
    if base:
        delta = size - was[kept]
        print(f"  {delta / KB:+.0f} KB since {base[:10]}")
        judge.growth(delta, f"The program grew by {mb(delta)} since {base[:10]}, on every "
                     "platform.", PROGRAM_ADVICE)
    else:
        print("! no kept number for an ancestor of HEAD: growth is not judged, only the ceiling")
    judge.ceilings({row: size})
    # Only a passing number is kept, or a rerun would be judged against the failure.
    if args.local and not judge.failed and not git("status", "--porcelain", "--untracked-files=no"):
        write_note(ref, "HEAD", {kept: size})
    return finish(judge, {kept: size}, args.out)


def finish(judge: Judge, rows: dict[str, int], out: str | None) -> int:
    if out:
        Path(out).write_text("".join(f"{k} {v}\n" for k, v in rows.items()))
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
    judge, sizes = Judge("HEAD"), {}
    print("Packages about to be published:")
    for f in found:
        row, size = f"package/{package_name(f)}", f.stat().st_size
        print(f"  {f.name:52s} {size / KB / KB:7.2f} MB of {judge.of(row) / KB / KB:.2f}")
        parts: Counter = Counter()
        for path, n in zip_files(f).items():
            parts[part_of(path)] += n
        print("      " + ", ".join(f"{k} {mb(n)}" for k, n in parts.most_common() if n >= KB))
        sizes[row] = size
    judge.ceilings(sizes)
    return finish(judge, {}, None)


def cmd_record(args) -> int:
    rows = {k: int(v) for k, _, v in
            (line.rpartition(" ") for line in Path(args.file).read_text().splitlines())}
    # Another workflow may push numbers of its own at the same moment.
    for _ in range(5):
        fetch_notes()
        write_note(NOTES, "HEAD", rows)
        r = subprocess.run(["git", "push", "-q", "origin", f"{NOTES}:{NOTES}"], cwd=ROOT,
                           capture_output=True, text=True)
        if not r.returncode:
            print(f"kept {len(rows)} number(s) on {git('rev-parse', '--short', 'HEAD').strip()}")
            return 0
    raise CannotMeasure(f"could not push {NOTES}: {r.stderr.strip()}")


def cmd_trend(args) -> int:
    fetch_notes()
    cols = args.row or ["files/pi", "files/mips", "files/cc1", "files/android", "program/ubuntu"]
    print("  ".join(["commit    ", "date      ", *cols]) + "   (MB)")
    for commit in noted(NOTES)[:args.n]:
        rows = read_note(NOTES, commit)
        print("  ".join([commit[:10], git("show", "-s", "--format=%cs", commit).strip(),
                         *(f"{rows[c] / KB / KB:.2f}".rjust(len(c)) if c in rows else
                           "-".rjust(len(c)) for c in cols)]))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("files")
    p.add_argument("--android", action="store_true", help="judge the tree Gradle staged too")
    p.add_argument("--out", help="write the numbers here, for `record`")
    p.set_defaults(run=cmd_files)
    p = sub.add_parser("program")
    p.add_argument("name")
    p.add_argument("binary")
    p.add_argument("--local", action="store_true", help="compare with this machine's own numbers")
    p.add_argument("--out", help="write the number here, for `record`")
    p.set_defaults(run=cmd_program)
    p = sub.add_parser("release")
    p.add_argument("path", nargs="+", help="a package, or a folder of them")
    p.set_defaults(run=cmd_release)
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
