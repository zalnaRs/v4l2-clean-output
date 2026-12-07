# V4L2 Clean Output

`v4l2-clean-output` captures frames from a V4L2 device and displays them on a
monitor leased through the Wayland `wp_drm_lease_device_v1` protocol. The
capture pipeline, Wayland/DRM output, command-line app, and terminal manager
are implemented in Rust. The separate Raylib GUI remains unchanged.

The output resolution and refresh rate are independently selectable. Vsync is
enabled by default and uses DRM page flips; `--no-vsync` requests asynchronous
page flips, which require support from the DRM driver.

The capture mode is independent of the output mode; frames are bilinearly
scaled when their dimensions differ. Supported single-planar formats are
YUYV, UYVY, NV12, YUV420, YVU420, RGB24, and BGR24. Frames are converted to
the DRM scanout format on the CPU.

## Requirements

- Linux with a Wayland compositor that advertises the DRM lease protocol.
- A V4L2 video capture device, accessible to the current user.
- Rust and Cargo, `pkg-config`, Wayland client development files, and
  `libclang` (required by the V4L2 bindings during compilation).
- ncurses development files for the terminal interface.

## Build

```sh
cargo build --release --bins
```

Or use CMake as a wrapper around Cargo:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

To also build the unchanged Raylib GUI, install Raylib and configure with
`-DBUILD_RAYLIB_GUI=ON`.

## Run

List display connectors offered by the compositor:

```sh
./target/release/v4l2-clean-output --list-connectors
```

Start capture using the connector's preferred resolution and refresh:

```sh
./target/release/v4l2-clean-output --video /dev/video0
```

Choose a connector, output mode, and vsync explicitly:

```sh
./target/release/v4l2-clean-output \
  --video /dev/video0 \
  --connector connector:42 \
  --width 1920 --height 1080 --refresh 60 \
  --vsync on
```

Use `--vsync off` or `--no-vsync` to disable page-flip synchronization.
Press Ctrl+C to release the display lease.

## Terminal UI

Run the ncurses interface to configure multiple logical monitors and capture
leases:

```sh
./target/release/v4l2-clean-output-tui
```

The UI queries `gdctl show` and `gdctl show --modes` at startup. On the
Monitors tab, **u** refreshes detected monitors and modes, **m** adds a logical
monitor, and **l** adds a leased monitor or moves a logical monitor to the
lease list. **e** edits a selected monitor, **d** removes it, and **g** applies
the display layout.

On the Capture Inputs tab, **a** adds a capture, **e** edits it, and **d**
removes it. **r** starts configured captures concurrently and **s** stops
them; rows show process status and recent output. The Settings tab edits the
`gdctl` and `v4l2-clean-output` paths and default vsync. The Profiles tab saves,
loads, and deletes JSON profiles. **Tab** cycles between tabs; **q** quits.
