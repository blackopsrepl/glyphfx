# glyphfx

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
| <b>beams</b><br><img src="docs/effects/beams.gif" width="400" alt="beams"><br><sub>Create beams which travel over the canvas illuminating the characters behind them.</sub> | <b>binarypath</b><br><img src="docs/effects/binarypath.gif" width="400" alt="binarypath"><br><sub>Binary representations of each character move towards the home coordinate of the character.</sub> |
| <b>blackhole</b><br><img src="docs/effects/blackhole.gif" width="400" alt="blackhole"><br><sub>Characters are consumed by a black hole and explode outwards.</sub> | <b>bouncyballs</b><br><img src="docs/effects/bouncyballs.gif" width="400" alt="bouncyballs"><br><sub>Characters are bouncy balls falling from the top of the canvas.</sub> |
| <b>bubbles</b><br><img src="docs/effects/bubbles.gif" width="400" alt="bubbles"><br><sub>Characters are formed into bubbles that float down and pop.</sub> | <b>burn</b><br><img src="docs/effects/burn.gif" width="400" alt="burn"><br><sub>Burns vertically in the canvas.</sub> |
| <b>colorshift</b><br><img src="docs/effects/colorshift.gif" width="400" alt="colorshift"><br><sub>Display a gradient that shifts colors across the terminal.</sub> | <b>crumble</b><br><img src="docs/effects/crumble.gif" width="400" alt="crumble"><br><sub>Characters lose color and crumble into dust, vacuumed up, and reformed.</sub> |
| <b>decrypt</b><br><img src="docs/effects/decrypt.gif" width="400" alt="decrypt"><br><sub>Display a movie style decryption effect.</sub> | <b>errorcorrect</b><br><img src="docs/effects/errorcorrect.gif" width="400" alt="errorcorrect"><br><sub>Some characters start in the wrong position and are corrected in sequence.</sub> |
| <b>expand</b><br><img src="docs/effects/expand.gif" width="400" alt="expand"><br><sub>Expands the text from a single point.</sub> | <b>fireworks</b><br><img src="docs/effects/fireworks.gif" width="400" alt="fireworks"><br><sub>Characters launch and explode like fireworks and fall into place.</sub> |
| <b>highlight</b><br><img src="docs/effects/highlight.gif" width="400" alt="highlight"><br><sub>Run a specular highlight across the text.</sub> | <b>laseretch</b><br><img src="docs/effects/laseretch.gif" width="400" alt="laseretch"><br><sub>A laser etches characters onto the terminal.</sub> |
| <b>matrix</b><br><img src="docs/effects/matrix.gif" width="400" alt="matrix"><br><sub>Matrix digital rain effect.</sub> | <b>middleout</b><br><img src="docs/effects/middleout.gif" width="400" alt="middleout"><br><sub>Text expands in a single row or column in the middle of the canvas then out.</sub> |
| <b>orbittingvolley</b><br><img src="docs/effects/orbittingvolley.gif" width="400" alt="orbittingvolley"><br><sub>Four launchers orbit the canvas firing volleys of characters inward to build the input text from the center out.</sub> | <b>overflow</b><br><img src="docs/effects/overflow.gif" width="400" alt="overflow"><br><sub>Input text overflows and scrolls the terminal in a random order until eventually appearing ordered.</sub> |
| <b>pour</b><br><img src="docs/effects/pour.gif" width="400" alt="pour"><br><sub>Pours the characters into position from the given direction.</sub> | <b>print</b><br><img src="docs/effects/print.gif" width="400" alt="print"><br><sub>Lines are printed one at a time following a print head. Print head performs line feed, carriage return.</sub> |
| <b>rain</b><br><img src="docs/effects/rain.gif" width="400" alt="rain"><br><sub>Rain characters from the top of the canvas.</sub> | <b>randomsequence</b><br><img src="docs/effects/randomsequence.gif" width="400" alt="randomsequence"><br><sub>Prints the input data in a random sequence.</sub> |
| <b>rings</b><br><img src="docs/effects/rings.gif" width="400" alt="rings"><br><sub>Characters are dispersed and form into spinning rings.</sub> | <b>scattered</b><br><img src="docs/effects/scattered.gif" width="400" alt="scattered"><br><sub>Text is scattered across the canvas and moves into position.</sub> |
| <b>slice</b><br><img src="docs/effects/slice.gif" width="400" alt="slice"><br><sub>Slices the input in half and slides it into place from opposite directions.</sub> | <b>slide</b><br><img src="docs/effects/slide.gif" width="400" alt="slide"><br><sub>Slide characters into view from outside the terminal.</sub> |
| <b>smoke</b><br><img src="docs/effects/smoke.gif" width="400" alt="smoke"><br><sub>Smoke floods the canvas colorizing any characters it crosses.</sub> | <b>spotlights</b><br><img src="docs/effects/spotlights.gif" width="400" alt="spotlights"><br><sub>Spotlights search the text area, illuminating characters, before converging in the center and expanding.</sub> |
| <b>spray</b><br><img src="docs/effects/spray.gif" width="400" alt="spray"><br><sub>Draws the characters spawning at varying rates from a single point.</sub> | <b>swarm</b><br><img src="docs/effects/swarm.gif" width="400" alt="swarm"><br><sub>Characters are grouped into swarms and move around the terminal before settling into position.</sub> |
| <b>sweep</b><br><img src="docs/effects/sweep.gif" width="400" alt="sweep"><br><sub>Sweep across the canvas to reveal uncolored text, reverse sweep to color the text.</sub> | <b>synthgrid</b><br><img src="docs/effects/synthgrid.gif" width="400" alt="synthgrid"><br><sub>Create a grid which fills with characters dissolving into the final text.</sub> |
| <b>thunderstorm</b><br><img src="docs/effects/thunderstorm.gif" width="400" alt="thunderstorm"><br><sub>Create a thunderstorm in the terminal.</sub> | <b>unstable</b><br><img src="docs/effects/unstable.gif" width="400" alt="unstable"><br><sub>Spawn characters jumbled, explode them to the edge of the canvas, then reassemble them in the correct layout.</sub> |
| <b>vhstape</b><br><img src="docs/effects/vhstape.gif" width="400" alt="vhstape"><br><sub>Lines of characters glitch left and right and lose detail like an old VHS tape.</sub> | <b>waves</b><br><img src="docs/effects/waves.gif" width="400" alt="waves"><br><sub>Waves travel across the terminal leaving behind the characters.</sub> |
| <b>wipe</b><br><img src="docs/effects/wipe.gif" width="400" alt="wipe"><br><sub>Wipes the text across the terminal to reveal characters.</sub> | |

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
| <b>bannerwave</b><br><img src="docs/effects/bannerwave.gif" width="400" alt="bannerwave"><br><sub>A bright front reveals the text while every column rides a travelling sine, then the text lies flat.</sub> | <b>burnout</b><br><img src="docs/effects/burnout.gif" width="400" alt="burnout"><br><sub>Exit effect: the text holds, then burns away through ember colours, shades and rising sparks.</sub> |
| <b>comet</b><br><img src="docs/effects/comet.gif" width="400" alt="comet"><br><sub>Characters fly arcs from the bottom of the canvas on fading trails, land bright and cool into place.</sub> | <b>copper</b><br><img src="docs/effects/copper.gif" width="400" alt="copper"><br><sub>Copper bars bounce behind dimmed text, lighting whole rows, then a sweep settles the final colours.</sub> |
| <b>rotozoom</b><br><img src="docs/effects/rotozoom.gif" width="400" alt="rotozoom"><br><sub>The demoscene rotozoomer: the text, tiled endlessly, spins while the zoom breathes, then locks into place.</sub> | <b>stack</b><br><img src="docs/effects/stack.gif" width="400" alt="stack"><br><sub>Falling tetrominoes turn and lock into letters. A highlight sweeps out from the centre of each completed row, leaving its final gradient.</sub> |

## Benchmarks

glyphfx finished ahead of ttfx’s **fx** engine on **37/37** effects on a pseudo-terminal and **37/37** with output redirected to `/dev/null`. The geometric mean speedups were **2.18×** and **1.71×**, respectively.

`x86_64:12th Gen Intel(R) Core(TM) i5-12400` · best-of-5 ms, 200x50, seed 1. Times are wall-clock milliseconds for the whole animation, including process startup. Speedup is fx time divided by glyphfx time. Both use their default thread settings.

The PTY test drains a pseudo-terminal without drawing pixels. The redirected test writes complete frames, so it still measures formatting and output. Both use the same 190×46 text, a virtual clock and `--frame-rate 0`. The six originals have no ttfx counterpart and are excluded.

| Effect | glyphfx PTY | fx PTY | Speedup | glyphfx redirected | fx redirected | Speedup |
|---|---:|---:|---:|---:|---:|---:|
| beams | 57.509 | 103.964 | 1.81× | 9.512 | 11.663 | 1.23× |
| binarypath | 446.645 | 712.735 | 1.60× | 31.982 | 84.817 | 2.65× |
| blackhole | 106.635 | 208.463 | 1.95× | 54.113 | 74.697 | 1.38× |
| bouncyballs | 136.488 | 406.977 | 2.98× | 27.722 | 32.840 | 1.18× |
| bubbles | 191.367 | 600.576 | 3.14× | 32.165 | 41.635 | 1.29× |
| burn | 89.744 | 222.980 | 2.48× | 15.058 | 18.862 | 1.25× |
| colorshift | 170.673 | 237.970 | 1.39× | 17.352 | 27.930 | 1.61× |
| crumble | 126.143 | 207.769 | 1.65× | 35.513 | 58.402 | 1.64× |
| decrypt | 90.426 | 281.289 | 3.11× | 13.546 | 25.939 | 1.91× |
| errorcorrect | 63.834 | 274.388 | 4.30× | 16.035 | 21.362 | 1.33× |
| expand | 20.490 | 43.809 | 2.14× | 9.752 | 24.175 | 2.48× |
| fireworks | 111.604 | 203.275 | 1.82× | 36.095 | 81.120 | 2.25× |
| highlight | 7.680 | 15.675 | 2.04× | 2.669 | 4.642 | 1.74× |
| laseretch | 196.563 | 702.390 | 3.57× | 35.593 | 43.885 | 1.23× |
| matrix | 53.369 | 158.845 | 2.98× | 31.557 | 38.857 | 1.23× |
| middleout | 10.308 | 22.182 | 2.15× | 6.292 | 15.126 | 2.40× |
| orbittingvolley | 61.603 | 120.371 | 1.95× | 10.667 | 15.021 | 1.41× |
| overflow | 65.524 | 112.995 | 1.72× | 4.226 | 18.511 | 4.38× |
| pour | 85.858 | 303.812 | 3.54× | 17.370 | 19.869 | 1.14× |
| print | 33.706 | 303.904 | 9.02× | 9.822 | 13.881 | 1.41× |
| rain | 78.743 | 233.799 | 2.97× | 19.224 | 22.204 | 1.16× |
| randomsequence | 11.831 | 26.528 | 2.24× | 4.188 | 5.028 | 1.20× |
| rings | 155.647 | 257.304 | 1.65× | 50.294 | 123.026 | 2.45× |
| scattered | 71.165 | 119.032 | 1.67× | 10.132 | 29.832 | 2.94× |
| slice | 18.232 | 37.672 | 2.07× | 4.991 | 13.023 | 2.61× |
| slide | 46.384 | 81.575 | 1.76× | 8.414 | 16.752 | 1.99× |
| smoke | 43.035 | 71.746 | 1.67× | 8.230 | 9.624 | 1.17× |
| spotlights | 57.130 | 97.397 | 1.70× | 32.986 | 46.765 | 1.42× |
| spray | 74.815 | 116.067 | 1.55× | 26.540 | 34.379 | 1.30× |
| swarm | 213.885 | 463.909 | 2.17× | 62.304 | 129.398 | 2.08× |
| sweep | 14.869 | 28.416 | 1.91× | 4.369 | 7.648 | 1.75× |
| synthgrid | 25.828 | 60.511 | 2.34× | 5.864 | 11.315 | 1.93× |
| thunderstorm | 45.770 | 101.531 | 2.22× | 10.987 | 23.655 | 2.15× |
| unstable | 90.877 | 145.885 | 1.61× | 21.463 | 34.314 | 1.60× |
| vhstape | 95.440 | 166.744 | 1.75× | 14.823 | 33.704 | 2.27× |
| waves | 164.211 | 224.256 | 1.37× | 10.919 | 25.453 | 2.33× |
| wipe | 13.003 | 22.343 | 1.72× | 3.484 | 4.812 | 1.38× |

<details><summary>Single-thread timings on one CPU, including earlier ttfx engines</summary>

Same workload, pinned to one logical CPU with output sent to `/dev/null`. Times in ms.

| Effect | glyphfx | fx | x86-64 assembly | Rust 0.3.3 |
|---|---:|---:|---:|---:|
| beams | 12.168 | 21.198 | 28.241 | 336.260 |
| binarypath | 53.476 | 169.638 | 370.043 | 1672.464 |
| blackhole | 99.292 | 143.125 | 163.419 | 1109.576 |
| bouncyballs | 50.136 | 51.525 | 64.885 | 537.734 |
| bubbles | 66.604 | 73.881 | 94.515 | 797.091 |
| burn | 21.337 | 32.315 | 49.255 | 564.763 |
| colorshift | 18.425 | 38.885 | 34.087 | 670.775 |
| crumble | 48.481 | 83.918 | 105.513 | 488.569 |
| decrypt | 16.581 | 31.390 | 35.042 | 751.272 |
| errorcorrect | 20.991 | 32.286 | 40.946 | 542.181 |
| expand | 11.096 | 33.248 | 36.020 | 205.726 |
| fireworks | 50.417 | 114.647 | 134.560 | 582.449 |
| highlight | 3.285 | 5.775 | 7.306 | 70.222 |
| laseretch | 61.885 | 79.802 | 107.041 | 917.050 |
| matrix | 42.552 | 50.520 | 57.361 | 278.823 |
| middleout | 7.060 | 17.339 | 20.640 | 141.727 |
| orbittingvolley | 19.333 | 28.797 | 32.741 | 104.068 |
| overflow | 5.104 | 23.137 | 23.605 | 162.045 |
| pour | 29.631 | 32.110 | 38.220 | 392.857 |
| print | 10.397 | 13.373 | 14.907 | 577.499 |
| rain | 32.201 | 36.931 | 46.199 | 307.792 |
| randomsequence | 5.093 | 7.264 | 7.336 | 79.017 |
| rings | 63.832 | 156.875 | 196.698 | 902.828 |
| scattered | 13.648 | 43.125 | 50.806 | 255.694 |
| slice | 6.313 | 16.423 | 19.237 | 108.165 |
| slide | 10.589 | 24.633 | 28.834 | 129.796 |
| smoke | 9.305 | 16.040 | 20.218 | 285.528 |
| spotlights | 38.374 | 51.614 | 55.802 | 424.750 |
| spray | 33.976 | 48.276 | 56.432 | 217.123 |
| swarm | 91.733 | 179.424 | 209.351 | 1050.196 |
| sweep | 4.951 | 9.462 | 10.277 | 102.667 |
| synthgrid | 7.553 | 13.386 | 13.265 | 191.259 |
| thunderstorm | 14.298 | 27.984 | 35.983 | 545.425 |
| unstable | 25.387 | 54.631 | 62.553 | 330.117 |
| vhstape | 17.746 | 48.062 | 62.963 | 559.593 |
| waves | 13.006 | 29.239 | 35.568 | 924.501 |
| wipe | 6.403 | 8.687 | 9.896 | 110.500 |

</details>

[Raw measurements](docs/benchmarks/matrix.tsv) · [Benchmark script](tools/tests/matrix.py)

To reproduce on x86-64 Linux with Python 3.11+ and `taskset`, run `make` and `tools/parity/fetch_reference.sh` for glyphfx and ttfx 0.3.3. Build two more [ttfx](https://github.com/omacom/ttfx) checkouts with `cargo build --locked --release`: [14ed274](https://github.com/omacom/ttfx/commit/14ed2742596f0056b13e25d14a83ea851adc2294) for fx (0.5.1) and [73c7a44](https://github.com/omacom/ttfx/commit/73c7a44898a9954284c4ed7de0fe7225fa737e81) for assembly (requires NASM). Then run:

```sh
export GLYPHFX_TTFX=reference/target/release/ttfx
export GLYPHFX_TTFX_FX=/path/to/fx/target/release/ttfx
export GLYPHFX_TTFX_ASM=/path/to/asm/target/release/ttfx
python3 tools/tests/matrix.py
python3 tools/demo/gen_readme.py
```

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
