# Configuration

ATLAS-Terminal reads an optional INI-like file from:

1. `--config FILE` / `-c FILE` / `ATLAS_CONFIG` environment variable
2. `$XDG_CONFIG_HOME/atlas-terminal/atlas-terminal.conf`
   (default `~/.config/atlas-terminal/atlas-terminal.conf`)

Every key is optional. Unknown keys and malformed values are ignored; a missing or unreadable
config silently falls back to defaults.

## Options

| Key | Default | Notes |
| --- | --- | --- |
| `font_family` | `Noto Sans Mono` | Any Pango font family |
| `font_size` | `11` | Points |
| `theme` | `mango` | `mango`, `dracula`, `catppuccin`, `nord`, `gruvbox` |
| `scrollback` | `5000` | Lines kept in history (`0` disables) |
| `padding` | `10` | Inner padding in pixels |
| `shell` | `$SHELL` | Shell for new tabs/splits/windows |
| `cursor_shape` | `block` | `block`, `bar`, `underline` |
| `cursor_blink` | `true` | Boolean |
| `copy_on_select` | `true` | Copy on drag/double-click/triple-click/select-all |
| `scroll_lines` | `3` | Lines per wheel tick (1–50) |
| `bell` | `audible` | `off`, `audible`, `visual` |
| `hide_single_tab` | `false` | Hide the tab bar when only one tab is open |
| `statusline` | `true` | ATLAS Resonance statusline (alias `status_bar`) |
| `window_width` | `920` | Initial width in pixels |
| `window_height` | `620` | Initial height in pixels |
| `opacity` | `0.72` | 0.15–1.0 window opacity (alias `alpha`; accepts `72` too) |
| `word_chars` | `/.-_` | Extra characters treated as part of a word |
| `background` / `bg` | theme | Colour override, `#rrggbb` or `#rgb` |
| `foreground` / `fg` | theme | Colour override |
| `cursor_color` | theme | Colour override |
| `selection_background` | theme | Colour override |
| `selection_foreground` | theme | Colour override |

Booleans accept `true/false`, `yes/no`, `on/off`, `1/0`.

## Example

```ini
# ~/.config/atlas-terminal/atlas-terminal.conf

font_family = Noto Sans Mono
font_size = 11
theme = dracula

scrollback = 8000
padding = 12
copy_on_select = true
statusline = true
opacity = 0.72

# Optional overrides
# background = #1e1f29
# foreground = #f8f8f2
# cursor_color = #ffb454
```

Changes can be applied to a running window from the menu → **Reload config** — theme, font,
padding, statusline visibility and the other settings are re-applied to all open panes.

## Themes and live sync

The built-in themes (`mango`, `dracula`, `catppuccin`, `nord`, `gruvbox`) are always available.
On a Mango desktop, ATLAS-Terminal additionally follows the active theme pipeline:

- It reads the palette generated at `$XDG_CONFIG_HOME/foot/colors.ini`
  (or `$XDG_CACHE_HOME`/fallback `~/.config-mango/foot/colors.ini`).
- It watches that file and recolours every open window/tab as soon as it changes, so hover
  previews in `mango-theme` update live.
- `ATLAS_PALETTE=/path/to/colors.ini` overrides the palette location
  (`MT_PALETTE` is accepted as a fallback).

Explicit `background`/`foreground` overrides in the config win over both the built-in theme
and the live palette.

## Environment variables

| Variable | Purpose |
| --- | --- |
| `ATLAS_CONFIG` | Config file path (overrides default; `MT_CONFIG` fallback) |
| `ATLAS_PALETTE` | Live palette `colors.ini` path (overrides default; `MT_PALETTE` fallback) |

## CLI flags

```
atlas-terminal [OPTIONS] [DIRECTORY] [-- COMMAND [ARGS...]]

  -d, --directory DIR   Start in DIR
  --theme NAME          Built-in theme for this run
  -c, --config FILE     Alternate config file
  --font-size SIZE      Override font size for this run
  -e, -- COMMAND ARGS   Run COMMAND instead of the shell
  -v, --version         Print version
  -h, --help            Show help
```
