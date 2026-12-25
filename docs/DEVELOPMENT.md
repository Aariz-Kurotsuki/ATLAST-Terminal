# Development

## Build

```sh
make            # builds ./atlas-terminal
make clean
make install    # ~/.local/bin, desktop entry, icon
```

Dependencies: `gtk+-3.0`, `vterm`, `pangocairo`, plus `-lutil -lm`.
Compiler flags: `-O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations`.
Builds are expected to be warning-free — treat warnings as bugs.

## Design rules

1. **Light.** No new runtime dependencies (GTK3 + libvterm + Pango/Cairo only), no WebEngine,
   no GPU pipeline, no daemons. Idle CPU should be ~0%: timers do the minimum (the statusline
   ticks once a second and only filesystem probes are cached).
2. **Fast.** Redraw only damaged regions; keep the event path allocation-light; keep animation
   frames at 25 fps and stop them when idle.
3. **Safe.** Every file read, env lookup and timer callback must handle failure gracefully.
   A missing config, dead PTY or destroyed window must never crash or hang the
   terminal — fall back to defaults and log with `g_warning` only when genuinely unexpected.
4. **No blocking.** Never sleep, run a subprocess synchronously, or do heavy I/O on the main loop.

## Testing without touching the desktop

The terminal runs comfortably under Xvfb:

```sh
Xvfb :99 -screen 0 1000x640x24 -nolisten tcp &
DISPLAY=:99 GDK_BACKEND=x11 ./atlas-terminal -e sh -c 'printf "hello\n"; sleep 5' &
sleep 1.5
DISPLAY=:99 import -window root /tmp/atx.png
```

Useful checks:

- **Select-copy:** `xdotool` drag/double-click/`ctrl+shift+a`, then read
  `DISPLAY=:99 xsel --clipboard --output`.
- **Config fallback:** point `ATLAS_CONFIG` at a non-existent file and confirm
  the window still opens.
- **Statusline/header glass:** `Ctrl+Shift+B`, `Ctrl+Shift+Up/Down`; the HUD and footer should
  appear, the tab header alpha should change while the canvas stays opaque, and the wave should
  pulse during output.
- **Status file:** run with `ATLAS_CACHE_DIR=/tmp/at` in a tab and check
  `/tmp/at/atlas-terminal/status.json` exists, then disappears on exit.
- **Theme menu:** open menu → **Theme**, pick `nord`; the colors and statusline update live,
  `theme = nord` is written to the config (other lines preserved), and `status.json` reports
  `"theme":"nord"`. Nothing outside the terminal config changes.
- **Tabs/cursor trail:** the active tab is filled with the theme accent and readable in every
  theme; typing leaves a subtle fading underline trail, fish prompt/autosuggestion redraws leave
  no stray marks, and idle CPU returns to zero.
- **Fastfetch:** `contrib/fastfetch/` has a text-only preset that wraps no lines under the logo
  at the default 920 px window width. A config using `"logo": { "type": "kitty-direct" }` should
  show the PNG crisply at full resolution; scrolling moves it with the text and `clear` removes it.
- **Shell tools:** `atfind --version` should run from a new tab without path setup.

## Code map

| File | Responsibility |
| --- | --- |
| `src/config.[ch]` | Config parsing, built-in themes, atomic theme save, env resolution |
| `src/termview.[ch]` | `MtTerm`: PTY, libvterm, rendering, selection, scrollback, search |
| `src/main.c` | Window chrome, tabs/splits, menus (including Theme), shortcuts, statusline, HUD, CSS, status file |
| `atlas-terminal.svg` | Application icon (blue/black/white resonance star) |
| `atlas-terminal.desktop` | Launcher entry |

## Roadmap / ideas

- Per-command statusline segment (foreground process name).
- Optional clickable statusline segments (copy cwd, open git branch).
- Configurable keybindings.
- Session restore (tabs + cwds).
- Packaging (AUR `atlas-terminal-git`).
