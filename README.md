# hyprspaces

A Mission Control-style overview for [Hyprland](https://hypr.land): swipe up
with three or four fingers and the windows of your current space spread out
side by side, with every space shown as a live thumbnail along the top.

![The overview: windows of the current desktop below a bar of all spaces](docs/overview.jpg)

- **Finger-tracked gesture.** The overview follows your fingers while you
  swipe and settles open or closed when you let go, depending on how far and
  how fast you moved. Swipe down to close.
- **Automatic layout.** Windows keep their relative positions and sizes and
  are packed into rows to use as much of the screen as possible.
- **Spaces bar.** Every workspace on the monitor appears as a thumbnail with
  its wallpaper and windows. Spaces holding a full-screen app are labelled with
  the app's name.
- **Full-screen apps.** Opening the overview from a full-screen app shows the
  ordinary desktop behind it (its "home" space, see below). Closing it zooms
  back into the app.
- **Live thumbnails** that keep updating while the overview is open.
- **Desktop management.** Add desktops with the **+** button, close them with
  the **×** that appears on a hovered thumbnail, and drag thumbnails to
  reorder them.

![Adding a desktop, dragging it to a new position and closing it](docs/spaces.gif)

Controls while the overview is open:

| Input | Action |
| --- | --- |
| Click a window | Switch to it |
| Click a space thumbnail | Go to that space |
| Click empty space | Stay on the shown space |
| Drag a window onto a space thumbnail | Move the window there |
| Drag a window onto **+** | Move it to a new desktop |
| Drag a space thumbnail sideways | Reorder spaces |
| **+** | Add an empty desktop at the end |
| **×** on a hovered thumbnail | Close the desktop (its windows go to the neighbouring one); on a full-screen space, leave full screen |
| Three-/four-finger swipe sideways | Show the neighbouring space |
| Three-/four-finger swipe down, `Esc` | Close and return |
| Arrow keys, `Enter` | Pick a window and switch to it |
| `1`–`9` | Go to that space |
| `Tab` | Show the next space |

hyprspaces is not affiliated with Apple.

## Requirements

- Hyprland **0.56.x** with a Lua configuration (`hyprland.lua`). Plugins must
  be built against the exact Hyprland version you run.
- Hyprland development headers (`pkg-config hyprland`), a C++23 compiler,
  and `pixman-1 libdrm pangocairo libinput wayland-server xkbcommon lua`.

## Installation

### hyprpm

```sh
hyprpm add https://github.com/khasinski/hyprspaces
hyprpm enable hyprspaces
```

### From source

```sh
git clone https://github.com/khasinski/hyprspaces
cd hyprspaces
make
mkdir -p ~/.local/lib/hyprspaces
cp hyprspaces.so ~/.local/lib/hyprspaces/hyprspaces-0.2.0.so
```

When updating, copy each build to a **new file name** and point your config at
it. Overwriting a `.so` that Hyprland has loaded can crash the compositor.
Changing the path and reloading does not replace a loaded plugin, so unload the
old one first: `hyprctl plugin unload <old path>`.

## Configuration

In `hyprland.lua`:

```lua
hl.plugin.load(os.getenv("HOME") .. "/.local/lib/hyprspaces/hyprspaces-0.2.0.so")

-- Vertical three- and four-finger swipes open and close the overview.
for _, fingers in ipairs({3, 4}) do
  hl.plugin.hyprspaces.bind(fingers)
end

-- Desktops stay while empty, as on macOS; 1-5 exist from the start.
hl.plugin.hyprspaces.keep_spaces(5)

-- Optional: a key binding (pick a free combination).
hl.bind("SUPER + TAB", function() hl.plugin.hyprspaces.toggle() end)
```

`bind(fingers)` registers a vertical gesture. It fails if another gesture with
the same finger count already claims the vertical axis (for example
`hl.gesture({ fingers = 3, direction = "up", ... })` or a HyprExpo gesture);
remove that one first.

The Lua API:

| Function | Description |
| --- | --- |
| `hl.plugin.hyprspaces.bind(fingers)` | Register the swipe gesture for a finger count |
| `hl.plugin.hyprspaces.toggle()` | Open or close the overview |
| `hl.plugin.hyprspaces.active()` | Whether the overview is showing |
| `hl.plugin.hyprspaces.profile(on)` | Write frame timings to `$XDG_RUNTIME_DIR/hyprspaces-profile.txt` |
| `hl.plugin.hyprspaces.keep_spaces(n)` | Keep desktops alive while empty and create workspaces 1..n |
| `hl.plugin.hyprspaces.on_change(fn)` | Call `fn()` after spaces were added, closed or reordered |

### Adding, closing and reordering spaces

Spaces are Hyprland workspaces, numbered in bar order. Reordering and closing
renumber them so they stay in sequence (closing desktop 3 of 5 makes 4 and 5
the new 3 and 4); `exclusive-home-<id>` tags are updated to match.

Hyprland removes an empty workspace as soon as you leave it. `keep_spaces()`
keeps the desktops that exist when it is called, and every desktop added with
**+**, until you close them. Workspaces created another way (for example by
switching to an unused number) behave as usual. Use `keep_spaces()` instead of
`persistent` workspace rules: a rule would bring a closed desktop back on the
next configuration reload.

Sideways swipes inside the overview follow `gestures:workspace_swipe_invert`,
so they move in the same direction as your normal workspace swipes.

### Full-screen apps and their home space

When the current space holds a full-screen window, the overview shows an
ordinary space instead. If the full-screen window carries a tag
`exclusive-home-<id>`, workspace `<id>` is used; otherwise the nearest space
without a full-screen window. Setups that move full-screen windows to their own
space (like macOS) can tag each window with the space it came from to get
exact behaviour.

## How it works

While open, hyprspaces draws over the whole monitor at the end of each frame.
It renders each window into an offscreen buffer and composes thumbnails from
those buffers. Windows of the shown space refresh at up to 30 Hz, others once
a second, and nothing is re-captured during the open and close animations.
Buffers are kept for 30 seconds after closing so the next opening starts
instantly.

Hidden windows receive frame callbacks when captured (as with screen sharing)
so their thumbnails stay current.

## Limitations

- One monitor at a time: the overview opens on the focused monitor.
- Each window uses a buffer the size of the monitor while the overview is open
  and for 30 seconds afterwards (about 22 MB per window at 2880×1920).
- Thumbnails have square corners and no shadows.

## Development

Building with `make CXXFLAGS="-O2 -DHYPRSPACES_TEST"` adds
`hl.plugin.hyprspaces._test(op, ...)`, which drives the overview's own input
handlers (`move`, `down`, `up`, `key`) and reports its state (`state`). With it,
pointer interactions can be scripted through `hyprctl eval` in a nested
Hyprland session, for example one running on a headless output
(`hyprctl output create headless`). Release builds do not include it.

## License

[BSD 3-Clause](LICENSE).
