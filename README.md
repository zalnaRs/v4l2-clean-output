# V4L2 Clean Output

`v4l2-clean-output` is a standalone Linux command-line application. It captures
frames from a V4L2 device and displays them on a monitor leased through the
Wayland `wp_drm_lease_device_v1` protocol. It does not load OBS, link to libobs,
or read the OBS framebuffer.

The output resolution and refresh rate are independently selectable. Vsync is
enabled by default and uses DRM page flips; `--no-vsync` requests asynchronous
page flips, which require support from the DRM driver.

## Requirements

- Linux with a Wayland compositor that advertises the DRM lease protocol.
- A V4L2 video capture device, accessible to the current user.
- CMake, a C++20 compiler, `wayland-client`, `libdrm`,
  `wayland-protocols`, `wayland-scanner`, and ncurses.

The V4L2 capture mode is independent of the output mode; frames are bilinearly
scaled when their dimensions differ. Supported single-planar formats are YUYV,
UYVY, NV12, YUV420, YVU420, RGB24, and BGR24. Frames are converted to the DRM
scanout format on the CPU.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Run

List display connectors offered by the compositor:

```sh
./build/v4l2-clean-output --list-connectors
```

Start the capture using the connector's preferred resolution and refresh:

```sh
./build/v4l2-clean-output --video /dev/video0
```

Choose a connector, output mode, and vsync explicitly:

```sh
./build/v4l2-clean-output \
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
./build/v4l2-clean-output-tui
```

The UI queries `gdctl show` and `gdctl show --modes` at startup to load
connected monitors, available modes, and the existing logical layout. Press
**u** on the Monitors tab to refresh the inventory and modes. The active tab is
highlighted in the tab bar. **Tab** cycles through **Monitors**, **Capture
Inputs**, and **Settings**.

The Monitors tab shows logical monitors and leased monitors in separate lists
on the same page. **m** adds a detected logical monitor; **l** moves the
selected logical monitor to the lease list or adds another detected lease
monitor. **e** edits the selected monitor and **d** removes it. Logical monitor
mode selection offers modes queried from `gdctl show --modes`, plus a custom
mode entry. Leased monitor output width, height, and refresh are edited on this
same page. Press **g** to apply the complete display layout.

On the Capture Inputs tab, **a** adds a capture, **e** edits it, and **d**
removes it. Set **Lease monitor output** to choose which leased display
receives the input, and **V4L2 video device** to choose the source (for example,
`/dev/video0`). The capture uses the output dimensions and refresh configured
for that display. **r** starts the configured captures concurrently and **s**
stops them all; each row shows process status and latest output.

The Settings tab contains the `gdctl` and `v4l2-clean-output` executable paths
and the default vsync setting for newly added captures. Press **e** to edit a
setting and **q** to quit.
