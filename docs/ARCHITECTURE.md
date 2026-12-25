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
       config ->  config.c (parser, themes)
```

## `src/config.c`

- Parses the INI-style config with strict range checks; every read is guarded, unknown keys are
  ignored.
- Holds the five built-in themes as static `MtTheme` structs (16-colour palette, fg/bg, cursor,
  selection).
- `mt_config_save_theme()` rewrites only the `theme = ...` line of the terminal's config
  atomically (temp file + rename), preserving every other line and comment.

## `src/termview.c`

One `MtTerm` owns a `VTerm` + `VTermScreen`, a PTY (`forkpty`), a GIO watch on the PTY, the
rendered cell buffer, a scrollback ring and selection state.

- **Input:** `on_key_press` forwards to `vterm_keyboard_*` unless the combination is a reserved
  window shortcut (`is_reserved_shortcut`). Mouse press/motion/release implement drag,
  double-click word, triple-click line, shift-extend and scroll.
- **Output:** `io_in_cb` feeds the PTY into libvterm and flushes damage. Each read batch fires
  `on_activity` once, which drives the statusline resonance wave.
- **Rendering:** Cairo/Pango draws rows, selection, cursor, cursor trail and the bell flash.
  `on_draw()` reads the cairo clip extents and skips rows outside the exposed region, so the
  cursor blink timer (`term_redraw_cursor`) queues only the cursor cell instead of repainting
  the whole grid; unmapped widgets skip blink redraws entirely. The terminal canvas is always
  painted opaque; only the CSS-styled tab header and search bar take `header_transparency`
  (legacy `opacity` maps onto it at load).
- **Cursor trail:** `on_key_press` records the current cell before passing typed characters or
  editing keys (Backspace, Delete, arrows, Home/End) to libvterm, so program cursor repaints
  (fish prompts/autosuggestions, etc.) never create trail marks. A 28 ms timer runs only while a trail point is younger than 0.65 s, then stops, so idle
  CPU stays at zero. The trail is drawn as a thin fading underline (or hairline for bar cursors)
  and skips the live cursor cell, so it never reads as a second cursor. Disable with
  `cursor_trail = false`.
- **Images (kitty graphics):** `term_feed_input` scans PTY output for `ESC _ G` APC sequences
  before libvterm sees them. `kitty_graphics_apc` accepts transmit-and-display (`a=T`) with
  direct file paths (`t=f`, as sent by fastfetch `kitty-direct`) or direct PNG data (`t=d`),
  decodes the image with GdkPixbuf and places it at the cursor cell for `c`×`r` cells. Images
  are anchored to combined scrollback rows, hidden on the alternate screen, capped at 16, and
  drawn beneath the text grid.
- **Image lifetime:** capability queries (`a=q`) get an honest `ESC_Gi=…;OK|ENOTSUP` reply
  (PNG/file supported, raw RGB refused); delete (`a=d`) removes images. `vterm_write_segment`
  splits writes right after every `CSI J` so images overlapping the erased region are dropped
  in the same step as the text (a dying TUI that clears with `ESC[J` no longer leaves the
  fastfetch logo behind, while a shell prompt that erases only the lines below its logo keeps
  it visible). Leaving the alternate screen discards alt-screen images, and reset
  clears all of them.
- **Killed jobs (`pkill` a TUI):** an app killed with SIGTERM/SIGKILL never sends the
  sequences that restore mouse reporting, cursor visibility or the alternate screen.
  `screen_settermprop_cb` records the foreground job's process group (`mode_pgid`) when a
  mode is enabled. `term_sync_modes()` runs before each PTY read and on key/click/scroll
  (no timers, zero idle cost): if that job's process group is gone (or no children remain for
  shells without job control such as dash), `term_reset_modes()` restores mouse mode, cursor
  and blink and leaves the alternate screen. Because the check runs before the shell's
  post-crash output is fed, the main screen returns first and the job message, prompt and
  following output appear serially below it instead of being wiped by a late restore.
- **Selection:** every selection gesture runs `selection_copy_if_enabled()`, which publishes the
  text to both `CLIPBOARD` and `PRIMARY` and notifies the window so it can show the “Copied” HUD.

## `src/main.c`

- Builds the GTK chrome: a `GtkOverlay` wrapping the content box, a `GtkNotebook` of tabs, a
  search revealer, the ATLAS statusline and a floating HUD label.
- Generates one CSS provider per palette (`install_css`) covering tabs, buttons, popovers,
  menus, the search entry, the statusline and the HUD; translucent chrome uses RGBA so the
  compositor blur shows through.
- **Tabs:** the active tab is filled with the theme's ANSI accent (`palette[4]`) and a
  contrast-checked foreground (dark or white) so every built-in theme stays readable; inactive
  tabs and the header are tinted from the same accent.
- **Theme menu:** `apply_theme_choice()` updates `cfg->theme` on every window of the process,
  re-applies CSS, refreshes the cached statusline theme (and therefore the status file) and
  saves the choice via `mt_config_save_theme()`. It never writes outside the terminal config.
- **Statusline:** a 1 Hz timer updates only the clock; cwd, git branch and theme are cached and
  the filesystem probes run on cwd changes or every fifth tick. Labels are updated only when
  their text changes, and the tick is skipped entirely while the window is hidden or unmapped
  (the first visible tick does a full probe). The resonance wave is a 12 px
  `GtkDrawingArea` that only animates for ~0.5 s after output.
- **Header glass:** `install_css()` computes the alpha for the tab header/tabs and search bar
  from `header_transparency` only when the screen is composited (or `ATLAS_TERMINAL_GLASS=1`);
  without a compositor every surface stays opaque. `update_blur_region()` publishes
  `_KDE_NET_WM_BLUR_BEHIND_REGION` rectangles for the notebook tab header (height taken from
  the page offset) and the visible search bar when `header_blur` is on, refreshing on window
  resize, search reveal and tab-bar visibility changes. The canvas and statusline never take
  the glass effect. `ATLAS_TERMINAL_DUMP_CSS=path` writes the generated CSS for verification.
- **Opacity HUD:** `window_adjust_opacity()` changes `header_transparency` in 5% steps
  (0–80%, clamped), re-applies CSS and blur regions to all windows of the process and shows
  the pill HUD ("Header opacity") for ~1.1 s.
- **Status file:** `status_publish()` writes the ATLAS constellation status JSON atomically
  only when cwd/branch/theme/opacity/window count changes.

## Threading & safety model

- Everything runs on the GTK main loop; no worker threads, no locks.
- File reads are `g_file_get_contents`/`g_file_test` with NULL checks; failure means “keep the
  current value”, never an abort.
- Timers are stored on the window and removed in `window_destroy_cb`; PTY watches are removed in
  `term_free`.
- HUD/statusline callbacks re-validate their widgets before touching them.

## Extension points

- **New theme:** add an `MtTheme` in `config.c` (palette index 4 is the tab accent), a branch
  in `mt_theme_lookup()`, and the name to `THEME_NAMES` in `main.c` so it appears in the Theme
  menu.
- **New statusline segment:** add a label in `mt_build_window_ui()` and populate it in
  `statusline_update()` (cache anything that touches the filesystem).
- **New shortcut:** add the branch in `window_key_press()` and list the key in
  `is_reserved_shortcut()`.
