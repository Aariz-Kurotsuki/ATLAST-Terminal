# fastfetch for ATLAS-Terminal

ATLAS-Terminal understands the kitty graphics transmit-and-display sequences
for direct file paths (`t=f`, used by fastfetch `kitty-direct`) and direct PNG
data (`t=d`), so a `kitty-direct` logo renders at full PNG resolution. Sixel is
not supported.

```jsonc
"logo": {
  "type": "kitty-direct",
  "source": "/path/to/emblem.png",
  "width": 24,
  "height": 12,
  "padding": { "top": 4, "right": 2, "left": 2 }
}
```

This preset uses a truecolor half-block ANSI logo via `file-raw`, which every
256/truecolor terminal renders, including ones without kitty graphics support,
and keeps the key column wide enough so long values do not wrap under the logo.

Install (per user):

```sh
mkdir -p ~/.config/atlas-terminal
cp contrib/fastfetch/logo.ansi ~/.config/atlas-terminal/fastfetch-logo.ansi
cp contrib/fastfetch/config.jsonc ~/.config/fastfetch/config.jsonc
```

If you already have a fastfetch config, either merge the `logo`/`display` blocks
or call it explicitly:

```sh
fastfetch --config ~/.config/fastfetch/config.jsonc
```

For fish users, define a terminal-scoped wrapper so other terminals keep their
own logo:

```fish
if test "$TERM_PROGRAM" = atlas-terminal
    function fastfetch --wraps fastfetch
        command fastfetch --config ~/.config/fastfetch/config.jsonc $argv
    end
end
```

Put that in `~/.config/fish/conf.d/atlas-fastfetch.fish`. ATLAS-Terminal sets
`TERM_PROGRAM=atlas-terminal`, so the wrapper only activates inside it.
