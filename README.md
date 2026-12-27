# ASCII Tetris (`at`)

A complete, dependency-free Tetris game for the terminal, written in ANSI C
(C89) and built with GNU Make. The playfield, pieces, previews, ghost piece,
and menus are drawn entirely with ASCII characters and standard ANSI escape
sequences.

```text
  ASCII TETRIS                STATUS  PLAYING
  +--------------------+      NEXT
  |        [][]        |        []
  |        [][]        |      [][][]
  |                    |      [][]
  |                    |        [][]
  |                    |      []
  |                    |      [][][]
  |                    |
  |                    |      HOLD
  |                    |      --
  |                    |
  |                    |      SCORE
  |                    |      000000
  |                    |
  |                    |      LINES      LEVEL
  |                    |      0          1
  |                    |
  |                    |      BEST
  |        ::::        |      000000
  |        ::::        |
  +--------------------+
  Arrows/WASD move  Up/X/Z rotate  Space drop  C hold  P pause  Q quit
```

## Build and run

Requirements: a POSIX terminal (Linux, macOS, BSD), a C89 compiler, and GNU
Make. There are no third-party libraries.

```sh
make            # builds ./at with -std=c89 -pedantic -Wall -Wextra -Werror
make test       # runs the built-in engine self-tests
./at            # play
```

The game needs a terminal of at least **60x24** characters. If the window is
resized below that, play is frozen and a resize prompt is shown until the
window is large enough again.

## Controls

| Action | Keys |
| --- | --- |
| Move left / right | `Left` / `Right` or `A` / `D` |
| Soft drop (+1 per cell) | `Down` or `S` |
| Hard drop (+2 per cell) | `Space` |
| Rotate clockwise | `Up`, `W`, or `X` |
| Rotate counter-clockwise | `Z` (or `Ctrl+Z`) |
| Hold / swap piece | `C` |
| Pause / resume | `P` or `Esc` |
| Restart | `R` |
| Quit | `Q` or `Ctrl+C` |
| Start from title | `Enter`, `Space`, or `1`-`9` for a starting level |

On the title screen, `1`-`9` starts a game immediately at that level. On the
game-over screen, `Enter`, `Space`, or `R` starts a new game.

## Command-line options

```text
at [OPTIONS]

  --level N       Start at level 1-15 (default: 1)
  --seed N        Seed the randomizer for repeatable games
  --no-color      Disable ANSI colors (monochrome ASCII)
  --self-test     Run the engine self-tests and exit
  -h, --help      Show help and exit
  -V, --version   Show the version and exit
```

## Game rules and features

- **7-bag randomizer**: every group of seven pieces contains each tetromino
  exactly once, shuffled with a deterministic 32-bit xorshift generator.
- **SRS rotation and wall kicks**: full Super Rotation System kick tables for
  the I piece and the J/L/S/T/Z group. The O piece rotates in place.
- **Hold slot**: press `C` once per piece to store or swap the active piece.
- **Ghost piece**: `::` marks where the active piece will land.
- **Next queue**: the next three pieces are always shown.
- **Lock delay**: 500 ms with up to 15 move/rotate resets per piece.
- **Scoring**:
  - Single 100, double 300, triple 500, Tetris 800, multiplied by the current
    level.
  - Consecutive line clears earn a combo bonus of 50 x level for each clear
    after the first; a lock without a clear resets the combo.
  - Soft drop awards 1 point per cell and hard drop awards 2 points per cell.
- **Levels**: the level increases every 10 lines, up to 99. Gravity starts at
  one cell per second at level 1 and accelerates to 20 ms per cell.
- **Top-out handling**: spawn collision, or locking an entire piece in the
  hidden buffer above the visible playfield, ends the game.
- **Session best**: the best score is tracked across restarts.
- **Terminal care**: alternate screen, hidden cursor, raw input, resize
  handling, and terminal restoration on exit, `SIGINT`, `SIGTERM`, `SIGHUP`,
  `Ctrl+C`, or suspend/resume (`SIGTSTP`/`SIGCONT`).

## Source layout

Everything lives in `at.c` for easy, standalone compilation:

1. **Engine**: geometry, rotation and kick tables, 7-bag queue, collision,
   locking, line clearing, scoring, hold, gravity, and lock delay. The engine
   has no terminal dependencies.
2. **Self-tests**: 453 assertions covering shapes, bags, determinism,
   movement, SRS kicks, scoring, combos, levels, hold, ghost, gravity, lock
   delay, and game over.
3. **Terminal front end**: ANSI rendering into fixed buffers, previews,
   overlays, title screen, input decoding, resize/suspend/signal handling, and
   the main loop.

## Development notes

- The default build treats warnings as errors and enforces strict C89:
  `-std=c89 -pedantic -Wall -Wextra -Werror`.
- POSIX APIs are limited to terminal control (`termios`, `select`, `ioctl`),
  timing (`clock_gettime`), signals, and low-level I/O.
- `--seed N` makes piece sequences reproducible; combined with the level
  option it is useful for scripted runs.

## License

MIT. See [LICENSE](LICENSE).
