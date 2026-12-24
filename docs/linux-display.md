# Live windows on Linux

`--window` shows guest windows as windows of a Wayland compositor
(`src/host/linux/`). There is no X11 display: under an X server without a
Wayland compositor `--window` fails.

## Building

CMake uses the display when it finds `wayland-client` (1.22 or later),
`xkbcommon`, `wayland-scanner` and `wayland-protocols`; without one of them
it says so and builds champagne without `--window`. On Arch Linux:

```bash
pacman -S --needed base-devel cmake ninja python wayland wayland-protocols libxkbcommon
git submodule update --init
cmake -S . -B build -G Ninja
ninja -C build
```

## Windows

Each guest window has a surface of its own, with the frame and the shadow the
guest gave it. Its window level says what it is on the desktop:

| Guest level | On the desktop |
|---|---|
| 0-2 (documents, dialogs) | a window with a button in the taskbar |
| 3-99 (floating panels, the menu bar) | a window that belongs to the front document, so it is above it; empty while another program is used |
| 100 and up (menus, tooltips, what is dragged) | a popup, over the popup before it |

`--name` is every window's title and `--app-id` its application id, by which a
desktop finds the program's icon. The WindowServer does not learn the titles
AppKit gives its windows.

The guest draws in its own pixels. On a screen with a scale of 2 each becomes
four, without smoothing.

## Where windows are

An application of 10.6 places its windows itself, moves them (the server does
that for a drag of the title bar) and goes by where they are. Wayland has no
global coordinates; the experimental protocol `xx-zones-v1` adds them for a
part of the desktop, a zone. With it, the zone is the guest's display, and
windows are where the guest has them. Its description is in
`src/host/linux/xx-zones-v1.xml`, since wayland-protocols does not have it.

On a compositor without it (most have none today) the guest's display is the
size of the first output, and the compositor places each window, the menu bar
too. Everything in the windows works, because pointer positions are counted
from where the guest has the window; but dragging a title bar does not move
it.

## Input

Ctrl is Command, Alt is Option and the logo key is Control. Keys come from
the user's layout; on a layout without Latin letters, a shortcut uses the
Latin letter of the key. Held keys repeat as the compositor asks.

The desktop's ways to a window go to the application as the Dock's do
([dock.md](dock.md)): a window picked in the taskbar comes to the guest's
front, a minimized one is restored. Closing a window from the taskbar sends
Command-W, and closing the menu bar Command-Q. SIGTERM, SIGINT, SIGHUP and
the end of the compositor end the session in order.

With `--clipboard`, text on the clipboard is shared both ways ([pasteboard.md](pasteboard.md)).

## Not there yet

Drags and input methods are not shared with the desktop. The guest's cursor shapes are not shown.
