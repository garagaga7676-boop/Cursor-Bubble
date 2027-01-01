# cursor-bubble

A liquid bubble around the mouse cursor, for [Hyprland](https://hypr.land).

The head sits on the cursor and pulls the tail in with gravity. The tail has real momentum: it speeds up on the way
in, swings around when you turn a corner, and hits the head. Close together, the two melt into one ring.

It is a small C program that uses only the Wayland client library. The CPU draws the few pixels that change, and
nothing runs while the mouse rests. Clicks pass through. Over a fullscreen window it shows only while the mouse
moves, and over a fullscreen game it does not show at all.

## Install

Needs Hyprland (written and tested on 0.57), a C compiler, `make`, `pkg-config`, `wayland` and `wayland-protocols`.

    git clone https://github.com/garagaga7676-boop/Cursor-Bubble.git
    cd Cursor-Bubble
    make install        # builds it and copies it to ~/.local/bin

Start it with Hyprland, in `hyprland.lua`:

```lua
hl.layer_rule({ name = "cursor-bubble", match = { namespace = "^cursor-bubble$" }, no_anim = true })
hl.on("hyprland.start", function () hl.exec_cmd(os.getenv("HOME") .. "/.local/bin/cursor-bubble") end)
```

## Settings

Everything is in [`config.h`](config.h), with a comment on each value: colors, transparency and sizes, how bouncy the head is,
gravity, how long the tail circles, and more. After a change:

    make restart        # builds, installs, and replaces the running bubble

## Files

- `config.h`: all settings
- `cursor-bubble.c`: physics, drawing, Hyprland and Wayland parts, in that order
- `protocols/`: the layer-shell protocol by Drew DeVault, under its own license (see the file)
- `LICENSE`: MIT, for everything except `protocols/`
