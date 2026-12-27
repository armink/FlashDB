#!/usr/bin/env python3
"""
Revert gate: prove that a guarantee case really catches the defect it guards.

A test that has never been seen to fail proves nothing. For every entry in
.github/revert-gates.txt this script reverts the fix commit, builds the utest
image, runs it under QEMU and requires the named case to FAIL. If the case still
passes, the gate fails: the case does not test the defect.

The working tree must be clean, because the reverts are undone with
`git reset --hard` in a finally block.

Exit codes: 0 every gate holds, 1 a case did not catch its defect,
2 usage/precondition error, 3 infrastructure error (build or run).
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

RESULT_RE = re.compile(r"\[\s*(PASSED|FAILED)\s*\]\s*\[\s*result\s*\]\s*testcase\s*\(([^)]+)\)")
STARTED_RE = re.compile(r"\[\s*testcase\s*\]\s*\(([^)]+)\)\s*started")
ASSERT_RE = re.compile(r"\[\s*ASSERT\s*\]")
FAULT_RE = re.compile(r"data abort|prefetch abort|hard fault|Execption|assertion failed|backtrace:")

SOURCE_DIRS = ("src", "tests")
SOURCE_HEADERS = ("fdb_def.h", "fdb_low_lvl.h", "flashdb.h")


class Gate:
    def __init__(self, name, subject, testcase, unit):
        self.name = name
        self.subject = subject
        self.testcase = testcase
        self.unit = unit


def parse_manifest(path):
    gates = []
    with open(path, "r", encoding="utf-8") as manifest:
        for number, raw in enumerate(manifest, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            fields = [field.strip() for field in line.split("|")]
            if len(fields) != 4:
                raise SystemExit("%s:%d: expected 4 fields, got %d" % (path, number, len(fields)))
            gates.append(Gate(*fields))
    return gates


def run(cmd, cwd=None, env=None):
    """Run @cmd, return (returncode, combined output)."""
    proc = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, encoding="utf-8", errors="replace")
    return proc.returncode, proc.stdout


def git(repo, *args):
    return run(["git", "-C", repo] + list(args))


def resolve_subject(repo, subject):
    """Full SHA of the commit whose subject is exactly @subject, or None."""
    code, out = git(repo, "log", "--all", "--format=%H%x09%s")
    if code != 0:
        raise SystemExit("git log failed in %s:\n%s" % (repo, out))
    for line in out.splitlines():
        sha, _, text = line.partition("\t")
        if text.strip() == subject:
            return sha
    return None


def judge(log_text, testcase, unit):
    """
    Decide whether @testcase failed, and whether it is a failure this gate wants.

    utest runs the same case twice per boot (utest_run matches both `x` and
    `x.y`), so the log is cut into one segment per result line and every
    assertion is attributed to the segment it is printed in. Otherwise an
    assertion from one run could be paired with a result from the other.

    A case can also fail by bringing the target down or hanging it: it started,
    printed some output, and never reported a result. That is a stronger
    falsification than a failed assertion, not a reason to report "did not run",
    so it counts as a hold as well (the unit cannot be verified there, and the
    reason says so). A case that starts and prints nothing at all is reported as
    a miss, so an infrastructure hiccup is not mistaken for a caught defect.
    """
    segments = []
    asserts = []
    current = None
    output = 0
    fault_seen = False

    for line in log_text.splitlines():
        if FAULT_RE.search(line):
            fault_seen = True
        match = RESULT_RE.search(line)
        if match:
            verdict, name = match.group(1), match.group(2).strip()
            if name == testcase:
                segments.append((verdict, asserts, False))
            current = None
            asserts = []
            continue
        match = STARTED_RE.search(line)
        if match:
            current = match.group(1).strip()
            asserts = []
            output = 0
            continue
        if ASSERT_RE.search(line):
            asserts.append(line)
        if current is not None and line.strip():
            output += 1

    # started, never reported: the target went down or stopped making progress
    if current == testcase:
        segments.append(("CRASH", asserts, fault_seen or output > 0))

    if not segments:
        return False, "the case did not run (no start or result line for %s)" % testcase

    for verdict, segment_asserts, down in segments:
        if verdict == "FAILED":
            if unit is None or any(unit in line for line in segment_asserts):
                return True, "failed as expected"
        elif verdict == "CRASH":
            if down:
                return True, ("started and never reported a result%s" %
                              ("" if unit is None else
                               ", %s could not be verified" % unit))

    verdicts = ", ".join(verdict for verdict, _, _ in segments)
    if all(verdict == "PASSED" for verdict, _, _ in segments):
        return False, "the case still passes without the fix (result: %s)" % verdicts
    if any(verdict == "CRASH" for verdict, _, _ in segments):
        return False, "the case started and printed nothing before the run ended"
    return False, "the case failed, but not in %s (result: %s)" % (unit, verdicts)


def sync_sources(repo, bsp):
    package = os.path.join(bsp, "packages", "FlashDB")

    for directory in SOURCE_DIRS:
        target = os.path.join(package, directory)
        for name in sorted(os.listdir(os.path.join(repo, directory))):
            if name.endswith((".c", ".h")):
                shutil.copyfile(os.path.join(repo, directory, name), os.path.join(target, name))
    for name in SOURCE_HEADERS:
        shutil.copyfile(os.path.join(repo, "inc", name), os.path.join(package, "inc", name))


def build(bsp, scons, gran, jobs):
    env = dict(os.environ)
    env.setdefault("RTT_EXEC_PATH", "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin")
    return run([scons, "--global-macros=FDB_WRITE_GRAN=%d" % gran, "-j%d" % jobs, "-C", bsp], env=env)


def run_utest(runner, python, bsp):
    env = dict(os.environ)
    env.setdefault("RTT_EXEC_PATH", "/opt/gcc-arm-none-eabi-10-2020-q4-major/bin")
    return run([python, os.path.join(runner, "qemu_runner.py"),
                "--elf", os.path.join(bsp, "rtthread.elf"),
                "--sd", os.path.join(bsp, "sd.bin")], cwd=runner, env=env)


def read_log(runner):
    path = os.path.join(runner, "rtt_console.log")
    if not os.path.exists(path):
        return None
    with open(path, "r", encoding="utf-8", errors="replace") as log:
        return log.read()


def save_log(runner, log_dir, name):
    """Keep the log of every gate: the next gate overwrites rtt_console.log."""
    if not os.path.isdir(log_dir):
        os.makedirs(log_dir)
    target = os.path.join(log_dir, "rtt_console_%s.log" % name)
    shutil.copyfile(os.path.join(runner, "rtt_console.log"), target)
    print("  log %s" % target)


SELF_TEST_CASES = [
    # (description, log, testcase, unit, expected verdict)
    ("failed assertion in the case",
     "x [ testcase ] (tc.a) started\n"
     "x [    OK    ] [ unit     ] (helper:1) is passed\n"
     "x [  ASSERT  ] [ unit     ] at (f.c); func: (test_short\n"
     "x [  FAILED  ] [ result   ] testcase (tc.a)\n",
     "tc.a", "test_short", True),
    ("failed, but in another unit",
     "x [ testcase ] (tc.a) started\n"
     "x [  ASSERT  ] [ unit     ] at (f.c); func: (test_other\n"
     "x [  FAILED  ] [ result   ] testcase (tc.a)\n",
     "tc.a", "test_short", False),
    ("the case passes",
     "x [ testcase ] (tc.a) started\n"
     "x [    OK    ] [ unit     ] (test_short:1) is passed\n"
     "x [  PASSED  ] [ result   ] testcase (tc.a)\n",
     "tc.a", "test_short", False),
    ("the case never ran",
     "x [  PASSED  ] [ result   ] testcase (tc.other)\n",
     "tc.a", "test_short", False),
    ("started, then the target aborted",
     "x [ testcase ] (tc.a) started\n"
     "x [    OK    ] [ unit     ] (helper:1) is passed\n"
     "data abort:Execption:\n",
     "tc.a", "test_short", True),
    ("started, then stopped making progress",
     "x [ testcase ] (tc.a) started\n"
     "x [FlashDB][kv] still retrying\n",
     "tc.a", "test_short", True),
    ("started and printed nothing: not a caught defect",
     "x [ testcase ] (tc.a) started\n",
     "tc.a", "test_short", False),
    # one boot runs the same case twice: an assertion of the first run must not
    # be paired with the result of the second one
    ("assertion and result from different runs",
     "x [ testcase ] (tc.a) started\n"
     "x [  ASSERT  ] [ unit     ] at (f.c); func: (test_short\n"
     "x [  PASSED  ] [ result   ] testcase (tc.a)\n"
     "x [ testcase ] (tc.a) started\n"
     "x [  PASSED  ] [ result   ] testcase (tc.a)\n",
     "tc.a", "test_short", False),
]


def self_test():
    failures = 0

    for description, log, testcase, unit, expected in SELF_TEST_CASES:
        holds, reason = judge(log, testcase, unit)
        ok = holds == expected
        failures += 0 if ok else 1
        print("%-4s %-45s %s (%s)" % ("ok" if ok else "FAIL", description,
                                      "HOLD" if holds else "MISS", reason))

    return 0 if failures == 0 else 1


def check_gate(gate, repo, args):
    sha = resolve_subject(repo, gate.subject)
    if sha is None:
        return "ERROR", "commit not in history: %s" % gate.subject

    print("  revert %s (%s)" % (sha[:9], gate.subject))
    code, out = git(repo, "revert", "--no-commit", sha)
    if code != 0:
        return "ERROR", "git revert failed:\n%s" % out

    try:
        sync_sources(repo, args.bsp)
        git(args.bsp, "checkout", "--", "sd.bin")

        print("  build GRAN=%d" % args.gran)
        code, out = build(args.bsp, args.scons, args.gran, args.jobs)
        if code != 0:
            return "ERROR", "the reverted tree does not build:\n%s" % out[-3000:]

        print("  run utest")
        code, out = run_utest(args.runner, args.python, args.bsp)
        log = read_log(args.runner)
        if log is None:
            return "ERROR", "no rtt_console.log, runner output:\n%s" % out[-3000:]

        save_log(args.runner, args.log_dir, gate.name)
        holds, reason = judge(log, gate.testcase, gate.unit)
        return ("HOLD" if holds else "MISS"), reason
    finally:
        git(repo, "revert", "--quit")
        git(repo, "reset", "--hard", "HEAD")
        git(repo, "clean", "-fd", *SOURCE_DIRS)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--manifest", default=os.path.join(here, "..", "revert-gates.txt"))
    parser.add_argument("--repo", default=os.path.join(here, "..", ".."))
    parser.add_argument("--bsp", help="FlashDBAutoTestBSP checkout (needed to build)")
    parser.add_argument("--runner", help="UtestRunner checkout (needed to build)")
    parser.add_argument("--scons", default="scons")
    parser.add_argument("--python", default=sys.executable)
    parser.add_argument("--gran", type=int, default=1)
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    parser.add_argument("--only", action="append", default=[], metavar="NAME")
    parser.add_argument("--list", action="store_true", help="print the gates and exit")
    parser.add_argument("--self-test", action="store_true",
                        help="check the log judge against synthetic logs and exit")
    parser.add_argument("--dry-run", action="store_true", help="resolve the commits and exit")
    parser.add_argument("--check-log", metavar="FILE",
                        help="only judge an existing log, do not build or run")
    parser.add_argument("--log-dir", help="where to keep one log per gate "
                                          "(default: the runner checkout)")
    parser.add_argument("--testcase", default="")
    parser.add_argument("--unit", default=None)
    args = parser.parse_args()

    args.repo = os.path.abspath(args.repo)

    if args.self_test:
        return self_test()

    if args.check_log:
        if not args.testcase:
            raise SystemExit("--check-log needs --testcase")
        with open(args.check_log, "r", encoding="utf-8", errors="replace") as log:
            holds, reason = judge(log.read(), args.testcase, args.unit)
        print("%s: %s" % ("HOLD" if holds else "MISS", reason))
        return 0 if holds else 1

    gates = [gate for gate in parse_manifest(args.manifest)
             if not args.only or gate.name in args.only]
    if not gates:
        print("revert gate: nothing declared, skipping")
        return 0

    if args.list or args.dry_run:
        for gate in gates:
            sha = resolve_subject(args.repo, gate.subject)
            print("%-16s %-9s %s" % (gate.name, (sha or "MISSING")[:9], gate.subject))
        return 0

    if not args.bsp or not args.runner:
        raise SystemExit("--bsp and --runner are required to build and run")
    args.bsp = os.path.abspath(args.bsp)
    args.runner = os.path.abspath(args.runner)
    args.log_dir = os.path.abspath(args.log_dir) if args.log_dir else args.runner

    code, out = git(args.repo, "status", "--porcelain")
    if code != 0:
        raise SystemExit("git status failed in %s:\n%s" % (args.repo, out))
    if out.strip():
        raise SystemExit("the working tree of %s must be clean: the reverts are undone "
                         "with `git reset --hard`" % args.repo)

    results = []
    for gate in gates:
        print("gate %s: %s" % (gate.name, gate.testcase))
        verdict, reason = check_gate(gate, args.repo, args)
        print("  -> %s: %s" % (verdict, reason))
        results.append((gate, verdict, reason))

    print("")
    for gate, verdict, reason in results:
        print("%-16s %-6s %s" % (gate.name, verdict, reason))

    if any(verdict == "ERROR" for _, verdict, _ in results):
        return 3
    if any(verdict == "MISS" for _, verdict, _ in results):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
