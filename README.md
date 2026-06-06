# Matrix Rain

A fast, authentic terminal *digital rain* screensaver — half-width katakana
glyphs, white leading characters, smoothly fading green phosphor trails, and
automatic colour-depth detection.

> *(c) Copyright 2026 by Antony J. Ingram of UNIVERSAL I.T. SYSTEMS.*
> *Co-authored by Claude (Anthropic). All rights reserved.*

## Build

```sh
make
```

This produces a single self-contained binary, `./matrix`. The Makefile compiles
with `-O3 -march=native`, so the compiler is free to use AVX2 / AVX-512 / VNNI —
whatever your CPU advertises — when vectorising the per-frame work.

Run it:

```sh
./matrix
```

Quit with **q**, **ESC**, or **Ctrl-C**. The terminal is always restored on exit
(cursor shown, alternate screen left, attributes reset) — even on signals.

Install system-wide:

```sh
sudo make install      # -> /usr/local/bin/matrix
```

## Options

| Flag | Long form | Default | Meaning |
|------|-----------|---------|---------|
| `-s` | `--speed FACTOR`   | `1.0`  | Rain speed multiplier |
| `-d` | `--density FACTOR` | `1.0`  | Streak density multiplier |
| `-f` | `--fps N`          | `30`   | Target frames per second |
| `-c` | `--color MODE`     | `auto` | `auto` \| `true` \| `256` \| `16` |
| `-a` | `--ascii`          | off    | ASCII glyphs instead of katakana |
| `-B` | `--no-bold`        | off    | Don't embolden leading characters |
| `-h` | `--help`           |        | Help |
| `-v` | `--version`        |        | Version |

Examples:

```sh
./matrix -s 1.6 -d 1.4          # faster, denser rain
./matrix --color true           # force 24-bit colour
./matrix -a -c 16               # ASCII, 16-colour (for spartan terminals)
```

## How it works

- **Glyphs**: the authentic half-width katakana block (`U+FF66`–`U+FF9D`) plus a
  scattering of Latin digits and symbols, UTF-8 encoded once at startup.
- **Colour**: detected from `COLORTERM` / `TERM`. A 32-step green palette is
  precomputed per mode so the hot render loop is just table lookups.
  - **True colour**: a continuous 0→255 green ramp with a faint phosphor-blue
    glow on the brightest cells.
  - **256 colour**: the xterm green ramp (`22 28 34 40 46`).
  - **16 colour**: dim / normal / bright green, white head.
- **Motion**: each column runs up to three independent streaks with randomised
  speed, length and spacing, so the rain never looks like a flat wall. A bright
  white head leads a short glowing segment, a steady green body, and a fading
  tail.
- **Performance — built to stay smooth at any resolution, even on slow hardware:**
  - **Delta rendering.** Only the cells that actually changed since the last
    frame are emitted; the static black background is never retouched. On a
    400×100 fullscreen this is ~13× fewer cell updates and ~4× less data than a
    naive full redraw every frame (measure it yourself: `./matrix --stats
    400x100x400`). The cell-update count is what governs the terminal's repaint
    cost, so this is what removes the fullscreen stutter.
  - **Stable trail colours.** The body of each streak holds a constant green, so
    when a head steps to a new row only the few cells near its two ends change —
    instead of repainting the whole gradient every frame.
  - **Vertical-run cursor encoding.** Rain runs vertically, so consecutive
    changed cells in a column are advanced with a 2-byte `\b\n` (line-wrap and
    output post-processing are disabled) rather than a ~9-byte absolute cursor
    address.
  - One `write()` per frame from a double-buffered escape stream, colour escapes
    emitted only when the colour changes, frame-paced with `clock_gettime` +
    `nanosleep`. On a genuinely slow box, `-d 0.6` thins the rain further.
- **Robustness**: handles `SIGWINCH` (live terminal resize) and restores the
  terminal on every exit path.

## Requirements

A POSIX terminal that supports ANSI escapes and (ideally) a UTF-8 locale.
No external libraries beyond libm.
# matrix
# matrix
# matrix
