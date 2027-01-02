#!/usr/bin/env python3
"""Write README.md from the effect metadata plus the benchmark numbers.

Run after tools/demo/render_effects.py so the GIFs referenced here exist.
"""
import os
from statistics import geometric_mean

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

# (name, description) in the reference's order; descriptions match the CLI help.
EFFECTS = [
    ("beams", "Create beams which travel over the canvas illuminating the characters behind them."),
    ("binarypath", "Binary representations of each character move towards the home coordinate of the character."),
    ("blackhole", "Characters are consumed by a black hole and explode outwards."),
    ("bouncyballs", "Characters are bouncy balls falling from the top of the canvas."),
    ("bubbles", "Characters are formed into bubbles that float down and pop."),
    ("burn", "Burns vertically in the canvas."),
    ("colorshift", "Display a gradient that shifts colors across the terminal."),
    ("crumble", "Characters lose color and crumble into dust, vacuumed up, and reformed."),
    ("decrypt", "Display a movie style decryption effect."),
    ("errorcorrect", "Some characters start in the wrong position and are corrected in sequence."),
    ("expand", "Expands the text from a single point."),
    ("fireworks", "Characters launch and explode like fireworks and fall into place."),
    ("highlight", "Run a specular highlight across the text."),
    ("laseretch", "A laser etches characters onto the terminal."),
    ("matrix", "Matrix digital rain effect."),
    ("middleout", "Text expands in a single row or column in the middle of the canvas then out."),
    ("orbittingvolley", "Four launchers orbit the canvas firing volleys of characters inward to build the input text from the center out."),
    ("overflow", "Input text overflows and scrolls the terminal in a random order until eventually appearing ordered."),
    ("pour", "Pours the characters into position from the given direction."),
    ("print", "Lines are printed one at a time following a print head. Print head performs line feed, carriage return."),
    ("rain", "Rain characters from the top of the canvas."),
    ("randomsequence", "Prints the input data in a random sequence."),
    ("rings", "Characters are dispersed and form into spinning rings."),
    ("scattered", "Text is scattered across the canvas and moves into position."),
    ("slice", "Slices the input in half and slides it into place from opposite directions."),
    ("slide", "Slide characters into view from outside the terminal."),
    ("smoke", "Smoke floods the canvas colorizing any characters it crosses."),
    ("spotlights", "Spotlights search the text area, illuminating characters, before converging in the center and expanding."),
    ("spray", "Draws the characters spawning at varying rates from a single point."),
    ("swarm", "Characters are grouped into swarms and move around the terminal before settling into position."),
    ("sweep", "Sweep across the canvas to reveal uncolored text, reverse sweep to color the text."),
    ("synthgrid", "Create a grid which fills with characters dissolving into the final text."),
    ("thunderstorm", "Create a thunderstorm in the terminal."),
    ("unstable", "Spawn characters jumbled, explode them to the edge of the canvas, then reassemble them in the correct layout."),
    ("vhstape", "Lines of characters glitch left and right and lose detail like an old VHS tape."),
    ("waves", "Waves travel across the terminal leaving behind the characters."),
    ("wipe", "Wipes the text across the terminal to reveal characters."),
]

# glyphfx originals: no ttfx counterpart, documented in docs/ORIGINALS.md.
ORIGINALS = [
    ("bannerwave", "A bright front reveals the text while every column rides a travelling sine, then the text lies flat."),
    ("burnout", "Exit effect: the text holds, then burns away through ember colours, shades and rising sparks."),
    ("comet", "Characters fly arcs from the bottom of the canvas on fading trails, land bright and cool into place."),
    ("copper", "Copper bars bounce behind dimmed text, lighting whole rows, then a sweep settles the final colours."),
    ("rotozoom", "The demoscene rotozoomer: the text, tiled endlessly, spins while the zoom breathes, then locks into place."),
    ("stack", "Falling tetrominoes turn and lock into letters. A highlight sweeps out from the centre of each completed row, leaving its final gradient."),
]


def matrix_table():
    """Keep every claim tied to the same complete run."""
    with open(os.path.join(ROOT, "docs/benchmarks/matrix.tsv")) as f:
        machine = next(f).removeprefix("# machine ").strip()
        conditions = next(f).removeprefix("# ").strip()
        columns = next(f).split()
        rows = [line.split() for line in f if line.strip()]
    if columns != "# effect glyphfx_1 rust_1 asm_1 fx_1 glyphfx_pty fx_pty glyphfx_null fx_null".split():
        raise ValueError("unexpected benchmark columns")
    if [row[0] for row in rows] != [name for name, _ in EFFECTS]:
        raise ValueError("matrix must cover each shared effect in order")
    pty, null, main, single = [], [], [], []
    for name, *times in rows:
        g, rust, asm, fx, gt, ft, gn, fn = map(float, times)
        if not all(0 < float(t) < float("inf") for t in times):
            raise ValueError(f"invalid timing for {name}")
        pty.append(ft / gt)
        null.append(fn / gn)
        main.append(f"| {name} | {gt:.3f} | {ft:.3f} | {ft/gt:.2f}× | {gn:.3f} | {fn:.3f} | {fn/gn:.2f}× |")
        single.append(f"| {name} | {g:.3f} | {fx:.3f} | {asm:.3f} | {rust:.3f} |")
    return "\n".join([
        f"glyphfx finished ahead of ttfx’s **fx** engine on **{sum(r > 1 for r in pty)}/{len(rows)}** effects "
        f"on a pseudo-terminal and **{sum(r > 1 for r in null)}/{len(rows)}** with output redirected to `/dev/null`. "
        f"The geometric mean speedups were **{geometric_mean(pty):.2f}×** and **{geometric_mean(null):.2f}×**, respectively.",
        "", f"`{machine}` · {conditions}. Times are wall-clock milliseconds for the whole animation, "
        "including process startup. Speedup is fx time divided by glyphfx time. Both use their default thread settings.",
        "", "The PTY test drains a pseudo-terminal without drawing pixels. The redirected test writes "
        "complete frames, so it still measures formatting and output. Both use the same 190×46 text, "
        "a virtual clock and `--frame-rate 0`. The six originals have no ttfx counterpart and are excluded.", "",
        "| Effect | glyphfx PTY | fx PTY | Speedup | glyphfx redirected | fx redirected | Speedup |",
        "|---|---:|---:|---:|---:|---:|---:|", *main, "",
        "<details><summary>Single-thread timings on one CPU, including earlier ttfx engines</summary>", "",
        "Same workload, pinned to one logical CPU with output sent to `/dev/null`. Times in ms.", "",
        "| Effect | glyphfx | fx | x86-64 assembly | Rust 0.3.3 |", "|---|---:|---:|---:|---:|", *single,
        "", "</details>", "",
        "[Raw measurements](docs/benchmarks/matrix.tsv) · [Benchmark script](tools/tests/matrix.py)", "",
        "To reproduce on x86-64 Linux with Python 3.11+ and `taskset`, run `make` and "
        "`tools/parity/fetch_reference.sh` for glyphfx and ttfx 0.3.3. Build two more "
        "[ttfx](https://github.com/omacom/ttfx) checkouts with `cargo build --locked --release`: "
        "[14ed274](https://github.com/omacom/ttfx/commit/14ed2742596f0056b13e25d14a83ea851adc2294) "
        "for fx (0.5.1) and [73c7a44](https://github.com/omacom/ttfx/commit/73c7a44898a9954284c4ed7de0fe7225fa737e81) "
        "for assembly (requires NASM). Then run:", "", "```sh",
        "export GLYPHFX_TTFX=reference/target/release/ttfx",
        "export GLYPHFX_TTFX_FX=/path/to/fx/target/release/ttfx",
        "export GLYPHFX_TTFX_ASM=/path/to/asm/target/release/ttfx",
        "python3 tools/tests/matrix.py", "python3 tools/demo/gen_readme.py", "```",
    ])


def effects_table(effects=EFFECTS):
    rows = []
    for i in range(0, len(effects), 2):
        cells = []
        for name, desc in effects[i:i + 2]:
            cells.append(f"| <b>{name}</b><br><img src=\"docs/effects/{name}.gif\" width=\"400\" alt=\"{name}\"><br><sub>{desc}</sub> ")
        while len(cells) < 2:
            cells.append("| ")
        rows.append("".join(cells) + "|")
    return "\n".join(rows)


README = f"""# glyphfx

<p align="center">
  <img src="docs/images/glyphfx-mascot.png" width="360" alt="The GlyphFX Cursor Gecko mascot, with terminal glyphs resolving along its C-shaped tail">
</p>

Terminal text effects as a single C17 binary. Pipe text in, pick an effect:

```sh
ls -la | glyphfx decrypt
cat banner.txt | glyphfx beams
fortune | glyphfx --random-effect
git log --oneline -10 | glyphfx matrix
```

<p align="center">
  <img src="docs/effects/hero.gif" width="588" alt="the wipe effect resolving the glyphfx banner">
</p>

## How it works

Characters that move together share a clock. In `waves`, each group starts at
a different time and reads the same sequence of colours. In `binarypath`, one
moving head records the route for the bits that follow it.

On a POSIX terminal, glyphfx normally writes just the cells that changed.
Pipes and files receive complete frames. With pacing disabled, glyphfx can
format and write frames on a second thread while the effect advances. Set
`GLYPHFX_THREADS=1` to keep that work on the calling thread.

[Compare all 37 shared effects against ttfx](#benchmarks) or browse the
[six glyphfx originals](#glyphfx-originals).

## The effects

All 37, each with a full option surface (`glyphfx <effect> --help`).

|     |     |
|:---:|:---:|
{effects_table()}

## glyphfx originals

Six effects that ttfx does not have: four from the SolverForge demoscene
productions, and `rotozoom` and `stack`, written for glyphfx in the same spirit. They
follow the same contract (text in, the text in place at the end; `burnout` is
the one exit effect) but sit outside byte parity:
`--random-effect` draws them only when they are named in `--include-effects`,
and `make originals` holds them to determinism, golden streams and a
final-frame check instead. Details in [docs/ORIGINALS.md](docs/ORIGINALS.md).

|     |     |
|:---:|:---:|
{effects_table(ORIGINALS)}

## Benchmarks

{matrix_table()}

## Usage

```
<producer> | glyphfx [terminal options] <effect> [effect options]

glyphfx --help                 # the 37 effects, the 6 originals, and the terminal options
glyphfx                        # the same, when nothing is piped in
glyphfx <effect> --help        # options for one effect
glyphfx --random-effect        # surprise me (--include-effects / --exclude-effects to filter)
glyphfx --print-completion bash|zsh
```

Terminal options (canvas size and anchoring, color handling, frame rate, text
wrapping) go before the effect name; effect options after it. Option names,
defaults, metavars, choices, negative-value handling, and nargs match ttfx, so
existing invocations work with the binary name swapped.

On a colour terminal the help opens with the glyphfx wordmark, drawn by the
`highlight` effect. Piped, or under `NO_COLOR`, `TERM=dumb` or `--no-color`, it
is plain text, one option per line. A pipe with nothing in it still prints
`NO INPUT.`, as ttfx does.

## Building

Use a C17 compiler, Make and Python 3 for code generation. The POSIX build
uses libc, libm and POSIX threads.

```sh
make            # build/glyphfx
make check      # unit tests (pure-function, geometry, gradient, RNG goldens)
make debug      # ASan/UBSan build
make install    # PREFIX=/usr/local by default
make static     # static link (build/glyphfx-static)
```

## Fidelity

The parity suite compares complete frame streams byte for byte with ttfx 0.3.3
for the same input, options and seed. On a terminal, different escape sequences
can draw the same frame. The PTY suite compares successive screens, including
character styles, and checks the final cursor state.

```sh
make parity     # M0 input/canvas/anchoring option matrix
make effects    # every effect's frame stream across seeds and configs
tools/tests/cli_corpus.sh    # exit codes and stdout/stderr routing
tools/tests/tty_compare.py   # PTY screens, styles and final cursor state
tools/tests/tty_signals.py   # SIGINT/SIGTERM/close/resize behavior
```

The six originals have no oracle to match; `make originals` checks that they
are deterministic, match their recorded golden streams, and end on the right
final frame.

The oracle is a local ttfx checkout, fetched on demand and gitignored:

```sh
tools/parity/fetch_reference.sh
```

`make effects` expects `reference/target/release/ttfx` unless `GLYPHFX_TTFX` is
set. A single effect runs with `tools/parity/run_effects.sh <effect>`.

## Scope

CI runs byte comparisons on Linux/glibc and builds and tests on macOS.
Windows uses the single-threaded, full-frame output path.

## Project facts

`repo_facts.db` is a [nisaba](https://github.com/blackopsrepl/nisaba) store: an
append-only, temporal key-value log of this project's decisions, benchmarks,
releases and verification results, committed on purpose so the claims in this
repository carry provenance rather than living in chat. Read it with the
`nisaba` CLI:

```sh
nisaba repo_facts.db canon project.release.latest    # last recorded value of this key
nisaba repo_facts.db scan perf                        # everything under a prefix
nisaba repo_facts.db history perf.milestone.v1_0_0    # how a claim changed
```

For current releases, see the [changelog](CHANGELOG.md). The log is historical; `repo_facts.db.idx`, if present, is a disposable
index cache and is not committed.

## Credit

The original 37 effects and command-line conventions come from
[TerminalTextEffects](https://github.com/ChrisBuilds/terminaltexteffects)
by ChrisBuilds. [ttfx](https://github.com/omacom/ttfx) defines the behaviour
glyphfx tests for those effects.

## License

MIT. See [LICENSE](LICENSE); attribution is in [NOTICE](NOTICE).
"""


def main():
    open(os.path.join(ROOT, "README.md"), "w").write(README)
    print("wrote README.md")


if __name__ == "__main__":
    main()
