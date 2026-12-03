# hypr-peek

> **Personal, vibe-coded project.** This is a personal Hyprland plugin
> experiment. It is not a product, it is not professionally maintained, and it
> is not intended for production or critical systems. The code was generated
> with AI coding agents under the author's direction, and it has been checked
> mainly by using it. Treat it as experimental software and use it at your own
> risk.

`peek` slides every window on a monitor's active workspace toward the screen
edges, leaving a narrow strip of each window visible around the perimeter. The
wallpaper and a bottom-layer desktop stay visible and usable.

The main use case is pairing Peek with
[hypr-desk](https://github.com/hool1gan-dev/hypr-desk), the desktop-icons layer.
With both running, icons, desktop context menus, rename, and drag-and-drop stay
usable while the window strips occupy the screen edges.

## Status

`0.1.1` — adds optional trackpad gesture suppression. It has been tested only
on the setup described below. Other Hyprland versions and other
wlr-layer-shell desktops may work, but they are not supported.

## Tested on

- CachyOS/Arch Linux
- Hyprland 0.57.2 with the Lua config system
- hypr-desk on the bottom layer
- Noctalia shell
- one 1920x1200 display at scale factor 1

**Not tested:** fractional scaling, physical multi-monitor hotplug, grouped
windows, or compositors other than Hyprland. Expect rough edges if your setup
differs.

## What this is

- A personal, vibe-coded “show me the desktop” effect for Hyprland.
- A way to keep the wallpaper, desktop icons, and desktop context menus
  interactive while windows are tucked into screen-edge strips.
- Experimental software with no support guarantee.

## Companion app

The intended companion is [hypr-desk](https://github.com/hool1gan-dev/hypr-desk),
a desktop-icons layer for Hyprland. hypr-desk draws the wallpaper and icons on a
bottom layer; Peek moves windows out of the way so that desktop remains visible
and interactive during the effect.

If gloview 0.3.1+ is also installed, gate Peek triggers on its state so the
overview and Peek never run together:

```lua
hl.gesture({
    fingers = 4,
    direction = "up",
    action = function()
        if hl.plugin.gloview.is_open() then return end
        hl.plugin.peek.open()
    end,
})
```

## What this is not

- A general-purpose overview or window-management plugin.
- A production-ready compositor extension.
- A replacement for a full desktop environment.

## Features

- Toggle Peek with a Lua keybind, a `hyprctl` command, or an external hot-corner
  action.
- Moves every mapped, non-hidden window on the active workspace toward the
  monitor edges, leaving `reveal_px` pixels visible.
- Tiled, floating, pinned, fullscreen, and current grouped windows are included.
- Window sizes never change; clients receive no configure events for the move.
- Uses the existing `windowsMove` animation, so it follows the configured speed
  and bezier. Set `animate = false` to snap.
- Per-monitor by default, with optional `all_monitors`.
- Optional trackpad gesture suppression while Peek is open, with a finger and
  direction allowlist so the Peek toggle gesture still works.
- Desktop interaction stays live: icons, context menus, rename, drag and drop,
  and desktop keyboard focus work while Peek is open.
- Left-clicking a window strip focuses that window and closes Peek. Other mouse
  buttons pass through.
- The previously focused window is restored when Peek is closed from the
  keybind, an empty desktop click, or Escape.
- Auto-closes on window open/close, workspace or monitor changes,
  fullscreen/pin/float changes, layout changes, config reload, and plugin unload.
- Clean unload: positions, sizes, z-order, and focus are restored.

## Requirements

- Hyprland 0.57.2 with the Lua config system.
- CMake 3.19 or newer, Ninja or Make, and a C++23 compiler.
- `pkg-config`, Hyprland development headers, and Lua 5.5 development files.
- A desktop layer (for example hypr-desk) on the bottom layer if you want
  desktop interaction while Peek is open.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The plugin is written to `build/peek.so`.

## Install with hyprpm

```sh
hyprpm add https://github.com/hool1gan-dev/hypr-peek
hyprpm enable peek
hyprpm reload
```

After a Hyprland update, rebuild:

```sh
hyprpm update
```

Remove it with:

```sh
hyprpm disable peek
hyprpm remove https://github.com/hool1gan-dev/hypr-peek
```

### Manual load

```lua
hl.plugin.load("/absolute/path/to/build/peek.so")
```

`hl.plugin.load` is deferred. If `hl.plugin.peek.configure(...)` is called in the
same first-run config file, Hyprland reloads after loading the plugin and the
call takes effect then.

## Keybind

```lua
hl.bind("SUPER + grave", function()
    hl.plugin.peek.toggle()
end)
```

`.open()` and `.close()` are also registered.

## Command triggers

`hyprctl` commands are registered for shell and compositor integrations:

```sh
hyprctl peektoggle    # toggle
hyprctl peekopen      # open only
hyprctl peekclose     # close only
hyprctl peekstatus    # phase, window count, layout reassert count, last close reason
```

For example, a shell with built-in hot corners can run `hyprctl peekopen` when
the pointer enters a corner. No plugin hot-corner code is needed.

## Settings

```lua
hl.plugin.peek.configure({
    reveal_px = 56,
    animate = true,
    respect_reserved = true,
    all_monitors = false,
    close_on_escape = false,
    empty_click = "passthrough", -- "passthrough" or "close"
    desktop_namespace = "hypr-desk",
    suppress_gestures = false,
    gesture_allow = { "4up", "4down" },
})
```

The same values can be set declaratively after the plugin is loaded:

```lua
hl.config({
    plugin = {
        peek = {
            reveal_px = 56,
            empty_click = "passthrough",
            suppress_gestures = true,
            gesture_allow = "4up,4down",
        },
    },
})
```

`hl.plugin.peek.configure` overrides the config values until the next config
reload; on reload the overrides are cleared and the config file is parsed again.

### Defaults

| key | default | meaning |
|---|---|---|
| `reveal_px` | `56` | visible strip depth |
| `animate` | `true` | animate Peek open/close |
| `respect_reserved` | `true` | keep strips inside the workspace work area |
| `all_monitors` | `false` | peek every monitor instead of the one under the cursor |
| `close_on_escape` | `false` | close on Escape only when no layer surface has keyboard focus |
| `empty_click` | `"passthrough"` | `"close"` makes a non-strip click close Peek and restore focus |
| `desktop_namespace` | `"hypr-desk"` | desktop layer namespace used for focus checks |
| `suppress_gestures` | `false` | block trackpad gestures while Peek is open except the allowlist |
| `gesture_allow` | none | gesture allowlist, e.g. `{ "4up", "4down" }` |

## Animation

Peek uses the existing `windowsMove` animation leaf, so it follows the user's
window-move speed and bezier:

```lua
hl.animation({ leaf = "windowsMove", enabled = true, speed = 5, bezier = "default" })
```

A separate `peek` animation leaf is not available in Hyprland 0.57: there is no
public API for creating a new animation-tree node, and `hl.animation` rejects
unknown leaves.

## Gesture suppression

`suppress_gestures = true` blocks trackpad swipe and pinch gestures while Peek is
open, except for the gestures in `gesture_allow`. This is useful when another
gesture (for example a 3-finger overview) conflicts with Peek.

An allowlist entry is `<fingers><direction>`:

- `4up` — four fingers up
- `4down` — four fingers down
- `4` or `4any` — any four-finger direction
- `4horizontal`, `4vertical` — horizontal or vertical four-finger swipes
- `4pinch` — both four-finger pinch directions
- `4pinchin`, `4pinchout` — a specific four-finger pinch direction
- `zoomin`/`zoomout` are accepted as aliases for `pinchin`/`pinchout`

Directions are evaluated after the same ~5 px threshold Hyprland uses, so a
blocked gesture never reaches the trackpad gesture manager, `hl.gesture`
callbacks, or another plugin such as gloview. A gesture already in progress
when Peek opens is allowed to finish, so Peek cannot cut off its own opening
gesture.

Pinch directions use the same naming as Hyprland: `pinch` allows both, while
`pinchin`/`pinchout` are resolved after the first update that crosses Hyprland's
0.1 scale threshold (`scale < 1` is treated as pinch-out, matching Hyprland).

Keybinds are not affected by this setting.

For example, to keep a 4-finger Peek toggle while blocking a 3-finger gloview
gesture:

```lua
hl.plugin.peek.configure({
    suppress_gestures = true,
    gesture_allow = { "4up", "4down" },
})
```

## Behaviour

- Left-click on a visible window strip focuses that window and closes Peek.
- Right and middle clicks are not swallowed; a strip click reaches the window,
  and a desktop click reaches the desktop layer.
- Opening Peek does not steal keyboard focus. Clicking the configured desktop
  layer gives it keyboard focus for rename and typing.
- Clicks on the desktop, icons, context menus, and top/overlay layers pass
  through while `empty_click = "passthrough"`.
- Pointer releases and motion are never intercepted, so drag and drop works.
- Clicking the desktop clears the active window; toggling Peek off restores the
  window that was focused before Peek opened.
- Auto-close does not steal focus from the event that caused it.
- Special-workspace windows are excluded. Peek is a no-op while a special
  workspace is active, and closes if one opens.
- Pinned windows visible on the active monitor are included even if their
  stored workspace is not the active one.
- Only the current member of a group is moved; switching group tabs closes Peek.

## Implementation notes

- Peek changes each window's animated render position, never its size, floating
  state, or layout target.
- Hyprland 0.57's hit test uses `layoutBox()` for tiled windows, so input would
  otherwise still land on the old layout position. Peek installs one function
  hook on `CViewHitTester::windowAt`: non-peek results pass through, displaced
  windows resolve from their rendered boxes, and old layout boxes are suppressed.
  This is the only function hook.
- Hit boxes and z-order are cached once per 16 ms watch tick, not recomputed per
  pointer event. When every visible window on a monitor is part of Peek and no
  client popup is under the cursor, the compositor's full decoration-aware hit
  test is skipped entirely.
- A begin-callback on each peeked window's position animation snaps back
  immediately if the layout reasserts a goal, avoiding a visible close/open
  twitch.
- The watch timer runs only while Peek is open. At rest no timer fires and no
  open-state listeners are registered; the input hook performs an immediate
  early return.

## Known limitations

- The ABI-sensitive function hook must be rebuilt for each Hyprland version.
- `all_monitors` peeks every enabled monitor; there is no per-monitor subset
  option.
- The plugin does not implement hot corners itself. Use a shell command action
  such as `hyprctl peekopen`.
- A desktop icon physically underneath a window strip is still covered by the
  strip; that is the rendered stacking order.

## Troubleshooting

If the plugin reports an ABI mismatch after a Hyprland update, rebuild it:

```sh
hyprpm update
```

or, for a manual build, re-run CMake against the newly installed headers.

`hyprctl peekstatus` reports whether Peek thinks it is open, the cached window
count, how many times a layout reassertion was corrected, and the last close
reason. It is useful when an input or focus problem needs diagnosis.

## License

MIT. See [`LICENSE`](LICENSE).
