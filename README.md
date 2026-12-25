<p align="center">
  <img src="icons/128x128/apps/atlas-terminal.png" width="128" alt="ATLAS-Terminal logo"/>
</p>

<h1 align="center">ATLAS-Terminal</h1>

<p align="center">
  A small, fast, native terminal emulator for Linux — with a few things the others don't have.
</p>

<p align="center">
  <img src="docs/screenshot.png" width="720" alt="ATLAS-Terminal screenshot showing the resonance statusline"/>
</p>

ATLAS-Terminal is written in C on top of [libvterm](https://www.leonerd.org.uk/code/libvterm/)
for the terminal engine and GTK3 + Pango/Cairo for rendering. No Electron, no WebEngine,
no GPU pipeline — just a tiny native window with tabs, splits and a statusline.

## What makes it different

- **ATLAS Resonance statusline** — a built-in footer showing the live working directory, git branch,
  active theme and clock, with a thin resonance wave that brightens in the accent colour
  while the terminal is producing output. (`Ctrl+Shift+B` toggles it.)
- **Header glass with compositor blur** — the tab header and search bar can turn
  translucent (0–80%, `header_transparency` / `header_blur`) while the terminal canvas and
  statusline stay solid. On a compositing window manager the compositor blurs behind those
  panels; without one they stay opaque. ``Ctrl+Shift+↑`` / ``Ctrl+Shift+↓`` adjust the header
  transparency live in 5% steps with a floating HUD. The legacy `opacity`/`alpha` key maps to
  `header_transparency` when the new key is absent. No config reload, no restart.
- **Terminal-only themes** — switch between `atlas`, `dracula`, `catppuccin`, `nord` and
  `gruvbox` live from menu → **Theme**. The choice applies to every ATLAS-Terminal window and
  is saved to the terminal's own config; Waybar, desktop themes and other apps are untouched.
- **Kitty-style chrome** — active tabs take the theme's accent colour with a contrasting
  bold label, and typed characters leave a short, smooth fading underline trail.
- **Kitty graphics images** — `kitty-direct` PNG logos (fastfetch, etc.) render at full
  resolution through the kitty graphics file/PNG sequences, with a text-safe fallback preset
  in `contrib/fastfetch/`.
- **Select-copy everywhere** — drag, double-click a word, triple-click a line, or `Ctrl+Shift+A`
  all copy to both the clipboard and PRIMARY, with a brief “Copied” confirmation.
- **Safe by construction** — guarded config reads, graceful fallbacks, cached
  filesystem probes, quiet error handling; a bad config never takes the terminal down.

And the essentials you expect: tabs, splits, searchable scrollback, truecolor, unicode/wide
characters, bracketed paste, reflow on resize, 256/16-colour palettes, themes.

## Install

Requirements (Arch): `base-devel`, `gtk3`, `libvterm`.

```sh
sudo pacman -S --needed base-devel gtk3 libvterm
git clone git@github.com:Aariz-Kurotsuki/ATLAST-Terminal.git
cd ATLAST-Terminal
make
make install        # per-user default: ~/.local (no sudo)
```

`make install` puts the binary, desktop entry and hicolor icons under
`~/.local` and refreshes the user menu/icon caches. For a system-wide
install (or packaging), override `PREFIX`/`DESTDIR`:

```sh
sudo make install PREFIX=/usr/local         # /usr/local system-wide
make install DESTDIR=/tmp/pkg PREFIX=/usr   # staged packaging install
sudo make uninstall PREFIX=/usr/local       # remove system-wide files
```

Menu/icon caches are refreshed only for real (non-staged) installs when
`update-desktop-database` / `gtk-update-icon-cache` are available.

## Quick start

```sh
atlas-terminal                    # open a shell in the current directory
atlas-terminal -d ~/Projects      # start in a directory
atlas-terminal --theme dracula    # override the theme for this run
# or while running: menu (☰) → Theme → pick a palette
atlas-terminal -e htop            # run a command instead of the shell
atlas-terminal -c my.conf         # use a different config file
atlas-terminal --help
```

## Documentation

| Document | What's inside |
| --- | --- |
| [docs/KEYBINDINGS.md](docs/KEYBINDINGS.md) | Every shortcut and mouse gesture |
| [docs/CONFIGURATION.md](docs/CONFIGURATION.md) | All config keys, defaults, themes and overrides |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | How the code is laid out and why |
| [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) | Building, testing, design rules, roadmap |
| [contrib/fastfetch/](contrib/fastfetch/README.md) | Terminal-safe fastfetch preset (ANSI logo, no kitty graphics) |

## Project layout

```
src/main.c        window, tabs, splits, menus, statusline, HUD, theme CSS
src/termview.c    libvterm screen, PTY I/O, rendering, selection, scrollback
src/config.c      config parser and built-in themes
src/*.h           shared structs and interfaces
atlas-terminal.desktop / icons/     desktop entry and hicolor PNG icons (16-512 px)
docs/             documentation and screenshot
```

## Integration (ATLAS constellation)

- **Publishes:** `<cache>/atlas-terminal/status.json` (contract v1: `node`,
  `contract`, `version`, `present`, `pid`, `updated`, `windows`, `cwd`, `branch`,
  `theme`, `opacity`). Written only when changed, removed on exit.
- **Hook:** read that file (dead `pid` or bad JSON = absent) for cwd/branch/theme/opacity
  (`opacity` mirrors the header opacity, 1 − `header_transparency`/100).
- **Consumes:** nothing external; uses its own config and built-in themes.
- Family rules: `~/Projects/atlas-family/CONTRACT.md`.

## License

MIT — see [LICENSE](LICENSE).
