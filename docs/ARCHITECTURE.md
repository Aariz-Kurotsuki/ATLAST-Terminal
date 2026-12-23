# Architecture

ATLAS-Terminal is deliberately small: three C files, no runtime dependencies beyond GTK3,
libvterm and Pango/Cairo.

```
              +------------------------------+
  keyboard -->|  main.c (window & chrome)    |--> GtkNotebook / splits / statusline
              +--------------+---------------+
                             | MtTheme + settings
              +--------------v---------------+
  PTY   <---->|  termview.c (MtTerm)         |----> libvterm screen + rendering
              +------------------------------+
                             ^
              +--------------+---------------+
       config ->  config.c (parser, themes)  <- colors.ini (live palette watch)
```

## `src/config.c`

- Parses the INI-style config with strict range checks; every read is guarded, unknown keys are
  ignored.
- Holds the five built-in themes as static `MtTheme` structs (16-colour palette, fg/bg, cursor,
  selection).
- `mt_theme_load_palette()` reads a foot-style `colors.ini` (`[colors-dark]` section:
  `background`, `foreground`, `cursor`, `selection-*`, `regular0-7`, `bright0-7`). It tries
  `ATLAS_PALETTE`/`MT_PALETTE`, then `$XDG_CONFIG_HOME/foot/colors.ini`, then
  `~/.config-mango/foot/colors.ini`, returning `FALSE` quietly if nothing readable exists.

## `src/termview.c`

One `MtTerm` owns a `VTerm` + `VTermScreen`, a PTY (`forkpty`), a GIO watch on the PTY, the
rendered cell buffer, a scrollback ring and selection state.

- **Input:** `on_key_press` forwards to `vterm_keyboard_*` unless the combination is a reserved
  window shortcut (`is_reserved_shortcut`). Mouse press/motion/release implement drag,
  double-click word, triple-click line, shift-extend and scroll.
- **Output:** `io_in_cb` feeds the PTY into libvterm and flushes damage. Each read batch fires
  `on_activity` once, which drives the statusline resonance wave.
- **Rendering:** Cairo/Pango draws rows, selection, cursor and the bell flash. Background alpha
  comes from the configured `opacity` so the whole surface stays RGBA.
- **Selection:** every selection gesture runs `selection_copy_if_enabled()`, which publishes the
  text to both `CLIPBOARD` and `PRIMARY` and notifies the window so it can show the “Copied” HUD.

## `src/main.c`

- Builds the GTK chrome: a `GtkOverlay` wrapping the content box, a `GtkNotebook` of tabs, a
  search revealer, the ATLAS statusline and a floating HUD label.
- Generates one CSS provider per palette (`install_css`) covering tabs, buttons, popovers,
  menus, the search entry, the statusline and the HUD; translucent chrome uses RGBA so the
  compositor blur shows through.
- **Statusline:** a 1 Hz timer updates only the clock; cwd, git branch and theme are cached and
  the filesystem probes run on cwd changes or every fifth tick. The resonance wave is a 12 px
  `GtkDrawingArea` that only animates for ~0.5 s after output.
- **Opacity HUD:** `window_adjust_opacity()` clamps to 25–100% in 5% steps, re-applies CSS to all
  windows of the process and shows the pill HUD for ~1.1 s.
- **Palette watch:** `setup_palette_monitor()` watches the palette directory with `GFileMonitor`,
  debounces changes by 90 ms, reloads the palette, regenerates CSS and repaints all panes.

## Threading & safety model

- Everything runs on the GTK main loop; no worker threads, no locks.
- File reads are `g_file_get_contents`/`g_file_test` with NULL checks; failure means “keep the
  current value”, never an abort.
- Timers are stored on the window and removed in `window_destroy_cb`; PTY watches are removed in
  `term_free`.
- HUD/statusline callbacks re-validate their widgets before touching them.

## Extension points

- **New theme:** add an `MtTheme` in `config.c` and a branch in `mt_theme_lookup()`.
- **New statusline segment:** add a label in `mt_build_window_ui()` and populate it in
  `statusline_update()` (cache anything that touches the filesystem).
- **New shortcut:** add the branch in `window_key_press()` and list the key in
  `is_reserved_shortcut()`.
