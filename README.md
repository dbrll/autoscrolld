# autoscrolld

Small (55KB) C daemon to integrate macOS gestures for a Logitech trackball:
autoscrolling, pinch-to-zoom, back/forward.

Made for the Logitech M570 trackball, should work with any trackball or mouse
that has a middle button and back/forward buttons.

## Features

| Action                         | Result                                        |
| ------------------------------ | --------------------------------------------- |
| Middle click                   | Autoscroll in any direction.                  |
| Hold middle button + move ball | Pinch-to-zoom.                                |
| Back / Forward buttons         | Three-finger swipe navigation (previous/next) |

## Install

Requires the Xcode Command Line Tools (`xcode-select --install`).

1. **Recommended:** create a signing certificate, so macOS keeps the
   Accessibility permission across rebuilds. In Keychain Access: _Certificate
   Assistant › Create a Certificate…_, name `autoscrolld`, identity type
   _Self-Signed Root_, certificate type _Code Signing_. Without it, the binary
   is ad-hoc signed and the permission must be granted again after each rebuild.
2. Build and install as a LaunchAgent, started at login:
   ```sh
   make install
   ```
3. Grant the **Accessibility** permission when asked (System Settings › Privacy
   & Security › Accessibility).

Other targets: `make stop`, `make restart`, `make log`, `make uninstall`.

> Stop the daemon (`make stop`) before removing its Accessibility permission.

## Options

Add them to `ProgramArguments` in `autoscrolld.plist.in`, then `make install`.

```
-g  zoom per pixel of ball movement (default 0.004)
-s  autoscroll speed, px/s per pixel of offset (default 4.0)
-c  autoscroll acceleration curve (default 80, smaller = steeper)
-z  autoscroll dead zone in pixels (default 6)
-Z  invert zoom direction
-A  invert autoscroll direction
-K  Back/Forward with ⌘[ / ⌘] instead of swipe
-v  verbose
```

Run `./autoscrolld -v` in a terminal to try it without installing.

## Caveats

- Zoom and swipe rely on undocumented macOS gesture events. They may break with
  a future macOS release.
- The middle click is hooked to autoscroll and no longer passed to apps (e.g.
  "open link in new tab").

## Credits

Swipe event synthesis is based on
[SensibleSideButtons](https://github.com/archagon/sensible-side-buttons) by
Alexei Baboulevitch.
