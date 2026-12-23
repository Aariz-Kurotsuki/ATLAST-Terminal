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
2. **Fast.** Redraw only damaged regions; keep the event path allocation-light; debounce file
   watches (90 ms) and animation frames (25 fps, stopped when idle).
3. **Safe.** Every file read, env lookup and timer callback must handle failure gracefully.
   A missing config, bad palette, dead PTY or destroyed window must never crash or hang the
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
- **Config fallback:** point `ATLAS_CONFIG` / `ATLAS_PALETTE` at non-existent files and confirm
  the window still opens.
- **Live palette:** edit a copy of `colors.ini` and confirm the window recolours after a moment.
- **Statusline/opacity:** `Ctrl+Shift+B`, `Ctrl+Shift+Up/Down`; the HUD and footer should appear
  and the wave should pulse during output.

For Mango-specific checks (blur, live palette sync), a nested headless Mango session works:

```sh
XDG_RUNTIME_DIR=/tmp/mango-rt WLR_BACKENDS=headless WLR_RENDERER=gles2 \
  mango -c minimal-config &
```

## Code map

| File | Responsibility |
| --- | --- |
| `src/config.[ch]` | Config parsing, themes, live palette loader, env resolution |
| `src/termview.[ch]` | `MtTerm`: PTY, libvterm, rendering, selection, scrollback, search |
| `src/main.c` | Window chrome, tabs/splits, menus, shortcuts, statusline, HUD, CSS, palette watch |
| `atlas-terminal.svg` | Application icon (blue/black/white resonance star) |
| `atlas-terminal.desktop` | Launcher entry |

## Roadmap / ideas

- Per-command statusline segment (foreground process name).
- Optional clickable statusline segments (copy cwd, open git branch).
- Configurable keybindings.
- Session restore (tabs + cwds).
- Packaging (AUR `atlas-terminal-git`).
