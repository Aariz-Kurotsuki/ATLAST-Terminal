# Keyboard & mouse shortcuts

## Tabs and panes

| Shortcut | Action |
| --- | --- |
| `Ctrl+Shift+T` | New tab (inherits the active shell's cwd) |
| `Ctrl+Shift+N` | New window (inherits cwd) |
| `Ctrl+Shift+D` | Split right |
| `Ctrl+Shift+E` | Split down |
| `Ctrl+Shift+W` | Close pane (closes the tab when it is the last pane) |
| `Ctrl+Shift+Q` | Quit the window |
| Hover tab + `×`, middle-click tab, or menu → Close tab | Close a specific tab |
| `Ctrl+PageUp` / `Ctrl+PageDown` | Previous / next tab |
| `Ctrl+Shift+Tab` / `Ctrl+Tab` | Previous / next tab |
| `Alt+1` … `Alt+9` | Jump to tab (`Alt+9` = last tab) |

## Selection and clipboard

| Shortcut / gesture | Action |
| --- | --- |
| Drag with left mouse | Select text, then auto-copy to clipboard **and** PRIMARY, with a “Copied” HUD |
| Double-click | Select and copy a word |
| Triple-click | Select and copy a line |
| `Shift`+click | Extend the current selection |
| `Ctrl+Shift+A` | Select everything (screen + scrollback) and copy |
| `Ctrl+Shift+C` | Copy current selection |
| `Ctrl+Shift+V` | Paste from clipboard |
| Middle-click | Paste from PRIMARY |
| Right-click | Context menu (Copy, Paste, Select All, Clear Scrollback, Reset Terminal) |

Auto-copy only happens when `copy_on_select = true` (the default). Set it to `false` if you want
selections to stay clipboard-free until you press `Ctrl+Shift+C`.

When a running program enables terminal mouse reporting (for example a TUI with clickable tabs or
panes), clicks, drags, wheel events and right-clicks are sent to that program. Hold `Shift` while
clicking or dragging to override the program: `Shift`+drag still selects text locally,
`Shift`+middle-click pastes PRIMARY, and `Shift`+right-click opens the terminal context menu.
The selection highlight stays visible while dragging and after release.

## Mouse reporting override (TUI apps)

| Gesture | Action |
| --- | --- |
| Left click / drag | Sent to the program when it enables mouse reporting |
| Wheel | Sent to the program when it enables mouse reporting (otherwise scrolls history) |
| `Shift`+left drag | Always selects text locally and highlights the selection |
| `Shift`+right click | Always opens the terminal context menu |
| `Shift`+middle click | Always pastes PRIMARY |

## Scrolling

| Shortcut | Action |
| --- | --- |
| Mouse wheel | Scroll history (`scroll_lines` per tick, default 3) |
| `Shift+PageUp` / `Shift+PageDown` | Scroll one page up / down |
| `Shift+Home` / `Shift+End` | Jump to top / bottom of history |
| `Ctrl+Shift+K` | Clear scrollback (not the visible screen) |

## Search

| Shortcut | Action |
| --- | --- |
| `Ctrl+Shift+F` | Open the search bar |
| `Enter` | Next match |
| `Shift+Enter` | Previous match |
| `Esc` | Close search and clear highlights |

## View and window

| Shortcut | Action |
| --- | --- |
| `Ctrl+Shift++` / `Ctrl+Shift+-` | Zoom in / out |
| `Ctrl+Shift+0` | Reset zoom |
| `Ctrl+Shift+↑` / `Ctrl+Shift+↓` | More opaque / more transparent (live HUD, 25%–100%) |
| `Ctrl+Shift+B` | Toggle the ATLAS statusline |
| `F11` | Fullscreen |

## Theme

The menu button (☰) → **Theme** lists the built-in palettes (`atlas`, `dracula`, `catppuccin`,
`nord`, `gruvbox`). Selecting one applies it live to every open ATLAS-Terminal window and saves
it in the terminal config; it does not change Waybar, the desktop theme, or other applications.
`Reload config` re-reads the config file, including `theme`.

## Notes

Shortcuts listed above are reserved by the window and are not sent to the running program.
Everything else — `Ctrl+C`, `Ctrl+D`, `Ctrl+L`, `Ctrl+Z`, function keys, arrows, `Alt` combinations
other than `Alt+1..9` — goes straight to the application via libvterm.
