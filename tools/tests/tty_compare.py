#!/usr/bin/env python3
"""PTY screen parity: run both binaries on a pty and compare what the terminal
shows. glyphfx sends a terminal only the cells that change while the oracle
redraws every frame, so the bytes differ by design; the sequence of distinct
screens (characters, styles) and the final cursor state must not."""
import fcntl
import os
import pty
import re
import struct
import subprocess
import sys
import termios

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
ORACLE = os.environ.get("GLYPHFX_TTFX", os.path.join(os.environ.get("CARGO_TARGET_DIR", os.path.join(ROOT, "reference/target")), "release/ttfx"))
SUBJECT = os.environ.get("GLYPHFX_BIN", os.path.join(ROOT, "build/glyphfx"))

TOKEN = re.compile(r"\x1b\[(\??[0-9;]*)([A-Za-z])|\x1b([78])|([\r\n])|([^\x1b\r\n])")


def run(binary, args, data, cols, rows):
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    env = {k: v for k, v in os.environ.items() if k not in ("COLUMNS", "LINES")}
    proc = subprocess.Popen([binary] + args, stdin=subprocess.PIPE, stdout=slave, stderr=subprocess.DEVNULL, env=env)
    os.close(slave)
    proc.stdin.write(data)
    proc.stdin.close()
    chunks = []
    while True:
        try:
            chunk = os.read(master, 65536)
        except OSError:
            break
        if not chunk:
            break
        chunks.append(chunk)
    os.close(master)
    proc.wait()
    return b"".join(chunks), proc.returncode


def screens(stream, cols, rows):
    """The distinct consecutive screens, and the final (cursor, screen) state.
    Raises on any sequence the emulator does not know."""
    text = stream.decode("utf-8")
    grid = [[(" ", "")] * cols for _ in range(rows)]
    r = c = 0
    wrap = False  # the last column was just written: the next character wraps
    saved = (0, 0, False)
    style = ""
    hidden = False
    seen = []

    def snap():
        now = tuple(tuple(line) for line in grid)
        if not seen or seen[-1] != now:
            seen.append(now)

    def down():
        nonlocal r
        if r == rows - 1:
            grid.pop(0)
            grid.append([(" ", "")] * cols)
        else:
            r += 1

    pos = 0
    while pos < len(text):
        m = TOKEN.match(text, pos)
        if not m:
            raise ValueError(f"unknown sequence {text[pos:pos + 12]!r}")
        pos = m.end()
        arg, final, dec, line, ch = m.groups()
        if dec == "7":
            saved = (r, c, wrap)
        elif dec == "8":
            snap()  # every frame starts by restoring the cursor
            r, c, wrap = saved
        elif line:
            wrap = False
            if line == "\r":
                c = 0
            else:
                down()
        elif ch:
            if wrap:
                c = 0
                down()
                wrap = False
            grid[r][c] = (ch, style)
            if c == cols - 1:
                wrap = True
            else:
                c += 1
        elif final == "m":
            style = "" if arg in ("", "0") else style + "|" + arg
        elif arg == "?25" and final in "hl":
            hidden = final == "l"
            if not hidden:
                snap()  # teardown: the closing newline may scroll the last frame
        else:
            n = int(arg or 1)
            if final == "A":
                r = max(0, r - n)
            elif final == "B":
                r = min(rows - 1, r + n)
            elif final == "G":
                c = min(cols, n) - 1
            elif final == "J" and arg == "0":
                grid[r][c:] = [(" ", "")] * (cols - c)
                for k in range(r + 1, rows):
                    grid[k] = [(" ", "")] * cols
            else:
                raise ValueError(f"unknown CSI {arg}{final}")
            wrap = False
    snap()
    return seen, (r, c, wrap, hidden, style)


def main():
    if not os.path.exists(ORACLE) or not os.path.exists(SUBJECT):
        print("oracle or subject missing", file=sys.stderr)
        return 2
    hello = b"Hello\nWorld\n"
    wide = "Hi \u754c!\nWorld\n".encode()
    full = "\n".join("abcdefghij" * 3 for _ in range(9)).encode()  # fills the width: pending wrap
    listing = subprocess.run([ORACLE, "--help"], capture_output=True, text=True).stdout
    known = re.findall(r"^  ([a-z]+)\s", listing, re.M)
    effects = [e for e in known if e != "help"]
    if len(effects) < 37:
        print(f"only {len(effects)} effects found in the oracle's help", file=sys.stderr)
        return 2
    cases = [(e, [], hello, 30, 10) for e in effects]
    cases += [(e, [], full, 30, 10) for e in ("wipe", "decrypt", "beams", "matrix", "swarm")]
    cases += [(e, [], wide, 30, 10) for e in ("wipe", "decrypt", "slide")]
    cases += [(e, v, hello, 30, 10) for e in ("randomsequence", "wipe", "decrypt") for v in (
        ["--reuse-canvas"], ["--no-eol"], ["--no-restore-cursor"], ["--no-color"], ["--xterm-colors"],
        ["--reuse-canvas", "--no-eol", "--no-restore-cursor"], ["--canvas-width", "0", "--canvas-height", "0"],
        ["--ignore-terminal-dimensions"])]
    passed = failed = oracle_bytes = subject_bytes = 0
    for effect, variant, data, cols, rows in cases:
        args = ["--seed", "42", "--frame-rate", "0", "--virtual-clock"] + variant + [effect]
        want, orc = run(ORACLE, args, data, cols, rows)
        got, src = run(SUBJECT, args, data, cols, rows)
        name = f"{effect} {' '.join(variant)} ({len(data)}B input)"
        try:
            (ws, wend), (gs, gend) = screens(want, cols, rows), screens(got, cols, rows)
        except ValueError as exc:
            failed += 1
            print(f"FAIL {name}: {exc}")
            continue
        oracle_bytes += len(want)
        subject_bytes += len(got)
        if orc != src or ws != gs or wend != gend:
            failed += 1
            at = next((i for i, (a, b) in enumerate(zip(ws, gs)) if a != b), min(len(ws), len(gs)))
            print(f"FAIL {name}: exit {orc}/{src}, screen {at} of {len(ws)}/{len(gs)}, end {wend}/{gend}")
            continue
        passed += 1
    print(f"tty compare: {passed} passed, {failed} failed ({oracle_bytes} -> {subject_bytes} bytes)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
