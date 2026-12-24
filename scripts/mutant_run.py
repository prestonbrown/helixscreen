#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which test cases notice each switchable break? Runs beside a MUTANTS=1 binary.

  mutant_run.py plan COVDIR OUTDIR [--per-mutant 40] [--sample N] [--only ids]
                                  [--among names | --outside names]
  mutant_run.py run BIN OUTDIR I/N [--first-fail]   one worker: every Nth break of the plan
  mutant_run.py host ROOT TREE OUTDIR WORKERS [--first-fail]   start the workers, on the docker host

COVDIR holds the <pid>.cov records of one run with no break active: which breaks each
case reaches. The plan lists, for each break, up to --per-mutant of the quick cases
reaching it; --among picks only the cases named in a file (one name a line), --outside
only the others, and a break with none to pick is left out. A worker runs them in one process with HELIX_MUTANT set and writes

  id  cases reaching it (of those --among/--outside allow)  cases run  state  indexes of the cases that failed

to OUTDIR/res-I.tsv; OUTDIR/cases.tsv lists the cases by index. state is ok, crash (the
case running when the process died counts as failed), hang, or error (no case ran, so
nothing was learned). --first-fail stops a break's run at its first failed case, for a
question that only needs to know whether any case catches it. Finished breaks are skipped, so a stopped run continues. Before
any break, a worker runs the cases it will use with none active. A red there belongs
to the container and would read as a catch, so those cases leave every pick
(OUTDIR/env-I.tsv lists them), and a worker with more than 1% of them red stops.

A break can turn any path or process id into the wrong one, so breaks run ONLY in the
containers `host` starts: no network, the tree read-only, a private /tmp, and the tests
as a user of their own.
"""

import argparse
import os
import random
import re
import resource
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from catch2_shard_tests import escape  # noqa: E402


UID = 4242  # the tests' own user inside a worker's container
SANDBOX = "HELIX_MUTANT_SANDBOX"  # set only by `host`, on the containers it starts


def plan(a):
    from test_covmap import read  # needs numpy, which a worker's container has not

    cases, reach, pickable = [], defaultdict(list), defaultdict(list)
    named = set((a.among or a.outside).read_text().splitlines()) if (a.among or a.outside) else None
    for p in sorted(a.cov.glob("*.cov")):
        for name, file, line, _tags, us, _n, failed, hits in read(p):
            if failed:
                continue  # red without a break: it can prove nothing
            i = len(cases)
            cases.append((name, file, line, us))
            ok = named is None or (name in named) == bool(a.among)
            for h in hits:
                reach[int(h)].append(i)
                if ok:
                    pickable[int(h)].append(i)
    a.out.mkdir(parents=True, exist_ok=True)
    for old in [*a.out.glob("res-*.tsv"), *a.out.glob("env-*.tsv")]:
        old.unlink()  # results of an older plan name other cases by these indexes
    (a.out / "cases.tsv").write_text(
        "".join(f"{i}\t{f}\t{ln}\t{us}\t{n}\n" for i, (n, f, ln, us) in enumerate(cases)))
    todo = sorted(pickable)
    if a.only:
        todo = sorted(set(map(int, a.only.read_text().split())) & set(todo))
    rng = random.Random(1)
    if a.sample and a.sample < len(todo):
        todo = rng.sample(todo, a.sample)
    rng.shuffle(todo)
    with (a.out / "plan.tsv").open("w") as f:
        for m in todo:
            r = random.Random(m)
            pick = sorted(pickable[m], key=lambda i: (cases[i][3] > 300_000, r.random()))[: a.per_mutant]
            f.write(f"{m}\t{len(pickable[m])}\t{','.join(map(str, sorted(pick)))}\n")
    print(f"{len(cases)} cases, {len(reach)} breaks reached, {len(todo)} planned")


def ask(binary, m, pick, cases, first_fail=False):
    """The state, the failed cases and the number of cases that ran, for one break."""
    budget = 20 + 4 * sum(cases[i][1] for i in pick) / 1e6
    left, failed, state, ran = list(pick), [], "ok", set()
    by_name = {cases[i][0]: i for i in pick}
    for _ in range(4):
        home = Path(tempfile.mkdtemp(prefix="hm-"))
        os.chown(home, UID, UID)
        (home / "in.txt").write_text("".join(f'"{escape(cases[i][0])}"\n' for i in left))
        env = dict(os.environ, HELIX_MUTANT=str(m), HOME=str(home), TMPDIR=str(home))
        p = subprocess.Popen(
            [binary, "--input-file", str(home / "in.txt"), "--reporter", "xml", "--out", str(home / "out.xml"),
             "--allow-running-no-tests", *(["--abort"] if first_fail else [])],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, user=UID, group=UID,
            extra_groups=[], start_new_session=True,
        )
        try:
            rc = p.wait(timeout=budget)
        except subprocess.TimeoutExpired:
            rc = None
            p.kill()
            try:
                p.wait(timeout=30)
            except subprocess.TimeoutExpired:
                pass  # stuck in the kernel with the kill pending: left behind, the break reads as a hang
        subprocess.run(["pkill", "-KILL", "-u", str(UID)], check=False)
        x = home / "out.xml"
        text = x.read_text(errors="replace") if x.is_file() else ""
        shutil.rmtree(home, ignore_errors=True)
        subprocess.run(["find", "/tmp", "/dev/shm", "-xdev", "-user", str(UID), "-delete"],
                       stderr=subprocess.DEVNULL, check=False)
        seen = []
        for part in re.split(r"(?=<TestCase name=)", text)[1:]:
            n = re.match(r'<TestCase name="([^"]*)"', part)
            i = by_name.get(ET.fromstring(f"<a>{n[1]}</a>").text or "") if n else None
            if i is None:
                continue
            seen.append(i)
            res = re.search(r'<OverallResult success="(true|false)"', part)
            if not res or res[1] == "false":
                failed.append(i)
        ran.update(seen)
        if rc is not None and 0 <= rc < 128 and "</Catch2TestRun>" in text:
            break
        if not seen:
            break  # died before its first case: nothing to pin on a case
        state = "hang" if rc is None else "crash"
        if first_fail and failed:
            break  # the case running at the crash failed: the break is caught
        rest = [i for i in left if i not in ran]
        if not rest or state == "hang":
            break
        left = rest
    if not ran:
        state, failed = "error", []
    return state, sorted(set(failed)), len(ran)


def run(a):
    # Breaks turn paths into wrong ones and the cleanup deletes files: never on a host.
    if os.environ.get(SANDBOX) != "1" or not Path("/.dockerenv").exists():
        sys.exit(f"mutant_run.py run: only inside the containers `host` starts ({SANDBOX} unset)")
    # A break that crashes writes no core. A host that pipes cores to a handler ignores a
    # limit of 0 and honors exactly 1 byte, and a break that reserves terabytes otherwise
    # makes the kernel walk every page of the dump before the process can die.
    resource.setrlimit(resource.RLIMIT_CORE, (1, 1))
    k, n = map(int, a.slice.split("/"))
    cases = []
    for ln in (a.out / "cases.tsv").read_text().splitlines():
        _i, _f, _l, us, name = ln.split("\t", 4)
        cases.append((name, int(us)))
    res = a.out / f"res-{k}.tsv"
    done = {int(s.split("\t")[0]) for s in res.read_text().splitlines() if s} if res.exists() else set()
    todo = []
    for row in (a.out / "plan.tsv").read_text().splitlines()[k::n]:
        m, pool, pick = row.split("\t")
        if int(m) not in done:
            todo.append((m, pool, [int(i) for i in pick.split(",")]))
    # The worker's cases with no break: one red there would be counted as a catch.
    env = a.out / f"env-{k}.tsv"
    if not env.exists():
        mine = sorted({i for _m, _p, pick in todo for i in pick})
        bad = []
        for i in range(0, len(mine), 200):
            state, failed, _ran = ask(a.bin, 0, mine[i : i + 200], cases)
            bad += failed if state != "error" else mine[i : i + 200]
        if len(bad) > max(5, len(mine) // 100):
            sys.exit(f"worker {k}: {len(bad)} of {len(mine)} cases fail with no break active; fix the container first")
        env.write_text("".join(f"{i}\n" for i in bad))
    bad = {int(i) for i in env.read_text().split()}
    with res.open("a") as out:
        for m, pool, pick in todo:
            pick = [i for i in pick if i not in bad]
            state, failed, ran = ask(a.bin, int(m), pick, cases, a.first_fail) if pick else ("error", [], 0)
            out.write(f"{m}\t{pool}\t{ran}\t{state}\t{','.join(map(str, failed))}\n")
            out.flush()


def host(a):
    docker = ["sudo", "-n", "docker", "run", "--rm", "--init", "--network", "none", "--cap-drop", "ALL",
              "--cap-add", "SETUID", "--cap-add", "SETGID", "--cap-add", "KILL", "--cap-add", "CHOWN",
              "--cap-add", "DAC_OVERRIDE", "--cap-add", "FOWNER", "--security-opt", "no-new-privileges",
              "--pids-limit", "600", "-e", f"{SANDBOX}=1", "--memory", "3g", "--cpu-shares", "2", "--tmpfs", "/tmp:exec,size=1g",
              "-v", f"{a.root}/trees/{a.tree}:/work/trees/{a.tree}:ro", "-v", f"{a.out}:/out",
              "-w", f"/work/trees/{a.tree}", "helixscreen/sanitizer:latest", "python3", "scripts/mutant_run.py", "run",
              "build/bin/helix-tests-mutants", "/out", *(["--first-fail"] if a.first_fail else [])]
    ps = [subprocess.Popen(["jobpool", "with-token", "--", *docker, f"{i}/{a.workers}"]
                           if shutil.which("jobpool") else docker + [f"{i}/{a.workers}"])
          for i in range(a.workers)]
    sys.exit(max(p.wait() for p in ps))


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
sub = ap.add_subparsers(required=True)
p = sub.add_parser("plan")
p.add_argument("cov", type=Path)
p.add_argument("out", type=Path)
p.add_argument("--per-mutant", type=int, default=40)
p.add_argument("--sample", type=int, default=0)
p.add_argument("--only", type=Path)
side = p.add_mutually_exclusive_group()
side.add_argument("--among", type=Path)
side.add_argument("--outside", type=Path)
p.set_defaults(go=plan)
p = sub.add_parser("run")
p.add_argument("bin")
p.add_argument("out", type=Path)
p.add_argument("slice")
p.add_argument("--first-fail", action="store_true")
p.set_defaults(go=run)
p = sub.add_parser("host")
p.add_argument("root")
p.add_argument("tree")
p.add_argument("out")
p.add_argument("workers", type=int)
p.add_argument("--first-fail", action="store_true")
p.set_defaults(go=host)
args = ap.parse_args()
args.go(args)
