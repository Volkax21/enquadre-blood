# enquadre-blood

A clean-room rewrite of [Enquadre](https://github.com/Microck/enquadre) in [Blood](https://github.com/anomalyco/blood) for Linux (Hyprland / wlroots Wayland) and Windows 10/11.

No background daemon, no Vulkan, no `wgpu`, no GPU shader cold-start. On Linux it captures directly over `wlr-screencopy-unstable-v1` and renders into `wl_shm` buffers with FreeType text. On Windows it uses Win32 GDI + DWM directly (`user32`, `gdi32`, `dwmapi`), builds as a standalone `.exe` with zero external DLLs, and exits as soon as you finish.

## Download

Prebuilt binaries are published on [Releases](https://github.com/Volkax21/enquadre-blood/releases/latest) (verified by `SHA256SUMS.txt`):

| Platform | Packages |
| --- | --- |
| Linux (x86_64, Wayland/wlroots) | `.AppImage` or `.tar.gz` |
| Windows 10/11 (x86_64) | Standalone `.exe` (zero external DLLs) |

## Benchmarks (Arch Linux / Hyprland, 1920x1080)

Measured on the same machine, median of 5 runs per binary against the extracted native ELF of Enquadre 0.1.22 (Rust / GPUI):

| Metric | enquadre-blood (0.1.0) | Enquadre Rust (0.1.22) |
| --- | --- | --- |
| Binary size (ELF / gzip) | **1.72 MB** / **0.89 MB** | 12.32 MB / 5.66 MB |
| Idle RAM | **0.0 MiB** (no daemon) | 8.8 MiB PSS (11.8 MiB RSS) |
| Capture overlay latency | **47.7 ms** (min 46.6 ms) | 63.6 ms (min 55.2 ms) |
| Capture overlay RAM | **16.4 MiB PSS** (27.8 MiB RSS) | 70.8 MiB PSS (90.0 MiB RSS) |
| Editor launch latency | **33.1 ms** (min 31.7 ms) | 57.0 ms (min 52.2 ms) |
| Editor RAM | **15.9 MiB PSS** (25.0 MiB RSS) | 23.4 MiB PSS (27.1 MiB RSS) |

Runtime shared libraries (`ldd`): `wayland-client`, `wayland-cursor`, `xkbcommon`, `freetype`, `fontconfig`, `libm`, `libc`.

## Features

- **Capture overlay**: freezes the active monitor at native resolution (`wlr-screencopy-unstable-v1` + `wlr-layer-shell` on Linux, `BitBlt` + borderless topmost Win32 window on Windows), single-pass dimming and border compositing, live pixel magnifier with `#RRGGBB` readout, single-instance lock so repeated hotkeys do not stack overlays, and floating Copy / Save / Edit bar.
- **Window snapping**: queries Hyprland's Unix socket directly (~0.2 ms) on Linux or enumerates visible DWM window bounds on Windows so hovering and single-clicking snaps to windows.
- **Annotation editor**: 12 tools (Select, Pen, Highlight, Arrow, Rectangle, Pixelate, Blackout, Spotlight, Numbered Step, Text, Eyedropper, Crop with undo), 7 ink swatches, 3 stroke widths, optional rounded frame, full undo/redo, clipboard copy (`wl-copy` on Linux, native Win32 CF_DIB / PNG on Windows), and PNG export.
- **Compatible config**: reads and writes `~/.config/Enquadre/settings.txt` on Linux and `%LOCALAPPDATA%\Enquadre\settings.txt` on Windows (`snap`, `magnifier`, `cursor`, `notifications`, `quick-copy`, `quick-save`, `delay`, `folder`, `after`, `region`).

## Dependencies

### Linux (Hyprland / wlroots)

Build-time:
- [Blood](https://github.com/anomalyco/blood) `0.0.24`
- `clang`
- Headers and libraries for `wayland-client`, `wayland-cursor`, `xkbcommon`, `freetype2`, `fontconfig`

Runtime:
- A wlroots Wayland compositor (`Hyprland`, `sway`, etc.) with `wlr-layer-shell-unstable-v1` and `wlr-screencopy-unstable-v1`
- `wl-copy` (from `wl-clipboard`) for clipboard support
- Optional: `notify-send` for notifications, `grim` as capture fallback

### Windows 10/11

Build-time:
- [Blood](https://github.com/anomalyco/blood) `0.0.24`
- `clang` and the MSVC C++ build tools (`user32`, `gdi32`, `dwmapi` from the Windows SDK)

Runtime:
- Standalone `.exe`, zero external DLLs (links only system `user32.dll`, `gdi32.dll`, `dwmapi.dll`).

## Build and install

Linux:

```sh
blood pkg fetch
blood test
blood build enquadre.main --release --opt=3 --lto=thin -o enquadre-blood
install -Dm755 enquadre-blood ~/.local/bin/enquadre
```

Windows (Developer PowerShell):

```powershell
blood pkg fetch
blood test
blood build enquadre.main --release --opt=3 --lto=thin -o enquadre-blood.exe
```

## Usage

```sh
enquadre                     # interactive capture overlay
enquadre --capture           # same as above
enquadre --capture --copy    # quick copy on mouse release
enquadre --capture --save    # quick save on mouse release
enquadre --countdown 3       # wait 3 seconds before capturing
enquadre path/to/image.png   # open an existing image in the editor
enquadre --version
```

Example Hyprland bindings:

```ini
bind = , Print, exec, ~/.local/bin/enquadre --capture
bind = SHIFT, Print, exec, ~/.local/bin/enquadre --capture --copy
bind = SUPER, Print, exec, ~/.local/bin/enquadre --capture --save
```

If your compositor applies window opacity globally, keep the editor opaque:

```ini
windowrulev2 = opacity 1.0 override, class:^(enquadre|enquadre-capture)$
```

## Shortcuts

Capture overlay:
- Drag: select region
- Click without dragging: select hovered window (Hyprland) or full monitor
- `Enter` / `Ctrl+C`: copy selection
- `Ctrl+S`: save selection
- `E`: open selection in editor
- `R`: restore last region
- `W`: toggle window snapping
- `M`: toggle magnifier
- `C`: copy hovered pixel `#RRGGBB` and exit
- `Arrow keys` / `Ctrl+Arrows`: nudge selection by 1 px / 10 px
- `Shift+Arrows`: resize selection
- `Esc` / right-click: cancel

Editor:
- `1`–`9`: Select, Pen, Highlight, Arrow, Rect, Pixelate, Blackout, Spotlight, Step
- `T` / `I` / `X` / `F`: Text, Eyedropper, Crop, Frame toggle
- `Ctrl+Z` / `Ctrl+Shift+Z` (`Ctrl+Y`): Undo / Redo
- `Ctrl+C` / `Ctrl+S`: Copy / Save
- `Esc`: cancel active action or quit

## Credits

- Design, workflow, and `settings.txt` format inspired by [Microck/enquadre](https://github.com/Microck/enquadre).
- Built with [anomalyco/blood](https://github.com/anomalyco/blood) (`0.0.24`).
- Wayland protocol bindings generated from `wayland-protocols` and `wlr-protocols`.

## License

MIT — see [LICENSE](LICENSE).
