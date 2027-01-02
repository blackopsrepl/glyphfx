#!/usr/bin/env python3
"""Full 37-effect performance matrix: glyphfx vs ttfx's engines.

Measure default threads on a drained PTY and /dev/null, then compare four
single-threaded engines on /dev/null. Use blocking wait rather than timed
polling, which rounds short runs up to the polling interval. The README
generator reads the completed measurements from docs/benchmarks/matrix.tsv.

Usage: tools/tests/matrix.py [--runs N]
"""
from __future__ import annotations

import argparse
import errno
import os
import platform
import pty
import random
import re
import signal
import subprocess
import tempfile
import termios
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "docs/benchmarks/matrix.tsv"
GF = str(ROOT / "build/glyphfx")
RUST = os.environ.get("GLYPHFX_TTFX", os.path.join(os.environ.get("CARGO_TARGET_DIR", str(ROOT / "reference/target")), "release/ttfx"))
ASM = os.environ.get("GLYPHFX_TTFX_ASM", "")
FX = os.environ.get("GLYPHFX_TTFX_FX", "")
EFFECTS = ["beams", "binarypath", "blackhole", "bouncyballs", "bubbles", "burn",
    "colorshift", "crumble", "decrypt", "errorcorrect", "expand", "fireworks",
    "highlight", "laseretch", "matrix", "middleout", "orbittingvolley", "overflow",
    "pour", "print", "rain", "randomsequence", "rings", "scattered", "slice", "slide",
    "smoke", "spotlights", "spray", "swarm", "sweep", "synthgrid", "thunderstorm",
    "unstable", "vhstape", "waves", "wipe"]
COLS, ROWS, SEED, TIMEOUT = 200, 50, 1, 300


def workload_input() -> bytes:
    rng = random.Random(1)
    words = ("alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi "
             "omicron pi rho sigma tau upsilon phi chi psi omega solver forge constraint "
             "schedule route").split()
    lines = []
    for _ in range(46):
        s = ""
        while len(s) < 190:
            s += rng.choice(words) + " "
        lines.append(s[:190])
    return ("\n".join(lines) + "\n").encode()


def machine_key() -> str:
    cpu = ""
    if Path("/proc/cpuinfo").exists():
        m = re.search(r"^model name\s*:\s*(.+)$", Path("/proc/cpuinfo").read_text(), re.M)
        if m:
            cpu = m.group(1).strip()
    if not cpu and platform.system() == "Darwin":
        cpu = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"],
                             capture_output=True, text=True).stdout.strip()
    return f"{platform.machine()}:{cpu or platform.processor() or 'unknown'}"


def pin() -> list[str]:
    if platform.system() == "Linux":
        from shutil import which
        if which("taskset"):
            try:
                allowed = sorted(os.sched_getaffinity(0))
            except AttributeError:
                allowed = []
            if allowed:
                return ["taskset", "-c", str(allowed[0])]
    return []


def measure(binary, effect, stdin, prefix, tty):
    cmd = prefix + [binary, "--seed", str(SEED), "--frame-rate", "0", "--virtual-clock",
                    "--canvas-width", str(COLS), "--canvas-height", str(ROWS), effect]
    env = dict(os.environ, TERM="xterm-256color", COLUMNS=str(COLS), LINES=str(ROWS))
    for key in ("GLYPHFX_THREADS", "TTFX_THREADS", "TTFX_ASM", "TTFX_FX"):
        env.pop(key, None)
    if prefix:
        env.update(GLYPHFX_THREADS="1", TTFX_THREADS="1")
    stdin.seek(0)
    master, output = pty.openpty() if tty else (None, subprocess.DEVNULL)
    try:
        if tty:
            termios.tcsetwinsize(output, (ROWS, COLS))
        start = time.perf_counter()
        p = subprocess.Popen(cmd, stdin=stdin, stdout=output, env=env)
    except BaseException:
        if tty:
            os.close(master)
        raise
    finally:
        if tty:
            os.close(output)
    old = signal.signal(signal.SIGALRM, lambda *_: p.kill())
    signal.alarm(TIMEOUT)
    try:
        if tty:
            try:
                while os.read(master, 1 << 20):
                    pass
            except OSError as exc:
                if exc.errno != errno.EIO:  # Linux signals PTY EOF with EIO.
                    raise
        if p.wait():
            raise SystemExit(f"{binary} {effect}: exit {p.returncode}")
        return (time.perf_counter() - start) * 1000
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, old)
        if tty:
            os.close(master)
        if p.returncode is None:
            p.kill()
            p.wait()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=5)
    runs = ap.parse_args().runs
    pinned = pin()
    engines = (GF, RUST, ASM, FX)
    if runs < 1 or not pinned:
        ap.error("use --runs >= 1 on Linux with taskset")
    if not all(Path(b).is_file() for b in engines):
        ap.error("build glyphfx and set GLYPHFX_TTFX, GLYPHFX_TTFX_ASM and GLYPHFX_TTFX_FX")
    rows = [f"# machine {machine_key()}", f"# best-of-{runs} ms, 200x50, seed 1",
            "# effect\tglyphfx_1\trust_1\tasm_1\tfx_1\tglyphfx_pty\tfx_pty\tglyphfx_null\tfx_null"]
    with tempfile.TemporaryFile() as stdin:
        stdin.write(workload_input())
        for effect in EFFECTS:
            values = []
            for bins, prefix, tty in ((engines, pinned, False), ((GF, FX), [], True),
                                      ((GF, FX), [], False)):
                samples = [[measure(b, effect, stdin, prefix, tty) for b in bins]
                           for _ in range(runs)]
                values.extend(min(col) for col in zip(*samples))
            rows.append(effect + "".join(f"\t{x:.3f}" for x in values))
            print(rows[-1], flush=True)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text("\n".join(rows) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
