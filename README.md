<div align="center">

<img src="data/xeon.svg" alt="Xeon logo" width="96" height="96" />

# Xeon

**A Vulkan-accelerated Wayland stacking compositor with hot-reloadable visual effects.**

[![Website](https://img.shields.io/badge/Website-xunflash.github.io%2Fxeon-38bdf8.svg)](https://xunflash.github.io/xeon/)
[![CI](https://github.com/Xunflash/xeon/actions/workflows/ci.yml/badge.svg)](https://github.com/Xunflash/xeon/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Xunflash/xeon?color=6366f1)](https://github.com/Xunflash/xeon/releases/latest)
[![License: GPL-2.0-only](https://img.shields.io/badge/License-GPL--2.0--only-blue.svg)](LICENSE)
[![wlroots 0.20](https://img.shields.io/badge/wlroots-0.20-informational.svg)](https://gitlab.freedesktop.org/wlroots/wlroots)
[![Vulkan 1.1](https://img.shields.io/badge/Vulkan-1.1-red.svg)](https://www.vulkan.org/)

**[Live Showcase & Interactive Demo](https://xunflash.github.io/xeon/)** · **[Download Packages](https://github.com/Xunflash/xeon/releases/latest)** · **[Plugin Docs](docs/PLUGINS.md)**

</div>

---

> [!NOTE]
> **Project Status & Upstream Notice:** Xeon is a personal, experimental fork of [labwc 0.20.3](https://github.com/labwc/labwc) maintained on a best-effort basis without guarantees of long-term upstream tracking. Please report issues regarding Xeon or `libxeon-fx.so` in [this repository's issue tracker](https://github.com/Xunflash/xeon/issues) — **not** to upstream `labwc`.

**Xeon** is a lightweight, Openbox-inspired Wayland stacking compositor forked from `labwc 0.20.3`. It preserves `labwc`'s clean protocol support and XML configuration while introducing a minimal, hot-reloadable C plugin ABI and a native Vulkan 1.1 compositor effects plugin (`libxeon-fx.so`) built for high-refresh-rate displays.

## Highlights

- **Native Vulkan 1.1 Effects (`libxeon-fx.so`)**
  - **Dual Kawase Frosted Blur & Liquid Glass** — multi-pass mip-chain blur with optical edge refraction, chromatic dispersion, specular rim highlights, saturation boost, and surface-alpha-masked layer-shell blur (for floating bars, docks, and notifications).
  - **Analytical SDF Corner Rounding & Hollow Gaussian Shadows** — crisp anti-aliased rounding on all 4 corners (for both SSD and CSD windows) and exterior-only analytical Gaussian shadows that avoid interior overdraw.
  - **120 Hz Spring Animations** — critically damped spring physics for open/close, minimize/unminimize, maximize/tile/unsnap morphing, interactive drag lift/tilt/inertia, crisp 1:1 edge resizing, and glass snap-zone previews.
  - **Deck Carousel Alt+Tab Switcher** — hardware-accelerated live-thumbnail window deck with frosted backdrop dimming, smooth focus transitions, and pointer interaction.
- **High-Refresh-Rate GPU Pipeline**
  - Direct-to-swapchain zero-blit rendering sharing wlroots' Vulkan device (`WLR_RENDERER=vulkan`) with zero-copy DMA-BUF presentation.
  - Dirty-rect blur reuse, multi-window opaque occlusion culling, pinned buffer lifetime tracking across frames in flight, and built-in `VK_QUERY_TYPE_TIMESTAMP` hardware GPU profiling (`XEON_FX_PROFILE=1`).
- **Hot-Reloadable C Plugin ABI**
  - Plugins are staged per generation under `$XDG_RUNTIME_DIR/xeon-plugins-<pid>/` before `dlopen()`, allowing rebuild-and-reload via `xeon --reconfigure`, `SIGHUP`, or the `ReloadPlugins` action without restarting your Wayland session.
  - Graceful fallback to stock `wlr_scene` rendering during session locks (`ext-session-lock`), magnifier usage, or when running without Vulkan.
- **Seamless `labwc` Compatibility**
  - Reads `~/.config/xeon/rc.xml` and automatically falls back to `~/.config/labwc/rc.xml` if present.
  - Installs cleanly side-by-side with `labwc` without file conflicts.
  - Preserves upstream Wayland protocols (`wlr-layer-shell`, `ext-foreign-toplevel`, `wlr-foreign-toplevel`, `ext-workspace`, `wlr-screencopy`, `ext-session-lock`, XWayland) untouched in core.

## Prebuilt Packages

Prebuilt native packages (including `xeon`, `libxeon-fx.so`, session entries, and `SHA256SUMS.txt`) are automatically built by GitHub Actions and published on [GitHub Releases](https://github.com/Xunflash/xeon/releases/latest):

| Distribution | Format | Architectures | Install Command |
| --- | --- | --- | --- |
| **Ubuntu 26.04 LTS** | `.deb` | `amd64`, `arm64` | `sudo apt install ./xeon_*_ubuntu26.04_*.deb` |
| **Debian Testing** | `.deb` | `amd64`, `arm64` | `sudo apt install ./xeon_*_debian-testing_*.deb` |
| **Fedora 44** | `.rpm` | `x86_64`, `aarch64` | `sudo dnf install ./xeon-*.fc44.*.rpm` |
| **Arch Linux** | `.pkg.tar.zst` | `x86_64` | `sudo pacman -U ./xeon-*-x86_64.pkg.tar.zst` |

Packaging recipes for local builds are also included under [`packaging/`](packaging/).

## Architecture

```text
+----------------------------------------------------------------------+
|  xeon (Wayland Stacking Compositor — wlroots 0.20, labwc 0.20.3 core)|
|  - Window management, input, protocols, Openbox XML config           |
|  - Minimal plugin loader & lifecycle hooks (include/plugin.h)        |
+----------------------------------+-----------------------------------+
                                   |  hot-reloadable C ABI (dlopen)
                                   v
+----------------------------------------------------------------------+
|  libxeon-fx.so (Native Vulkan 1.1 Effects Plugin — plugins/fx/)      |
|  - Shared wlroots VkDevice / VkQueue, zero-blit swapchain target     |
|  - Dual Kawase blur + Liquid Glass + SDF rounding + Gaussian shadows |
|  - Spring physics engine + Deck Carousel switcher + GPU profiler     |
+----------------------------------------------------------------------+
```

## Building from Source

### Dependencies

Core compositor dependencies match `labwc 0.20.3` (`wlroots-0.20`, `wayland-server`, `wayland-protocols`, `libxml-2.0`, `glib-2.0`, `cairo`, `pangocairo`, `libinput`, `xkbcommon`, `libdrm`, `pixman-1`, `libpng`, `librsvg-2.0`, `libsfdo`).

To build `libxeon-fx.so`, also install:
- **Vulkan headers & loader** (`vulkan-headers`, `vulkan-icd-loader` / `libvulkan-dev`)
- **GLSL-to-SPIR-V compiler** (`glslc` from `shaderc`)

<details>
<summary>Arch Linux</summary>

```sh
sudo pacman -S --needed base-devel meson ninja pkgconf wlroots0.20 \
  wayland-protocols libxml2 glib2 cairo pango libinput libxkbcommon \
  libdrm pixman libpng librsvg libsfdo xorg-xwayland \
  vulkan-headers vulkan-icd-loader shaderc scdoc
```

</details>

<details>
<summary>Debian Testing / Ubuntu 26.04+</summary>

```sh
sudo apt install meson ninja-build pkgconf libwlroots-0.20-dev \
  wayland-protocols libxml2-dev libglib2.0-dev libcairo2-dev \
  libpango1.0-dev libinput-dev libxkbcommon-dev libdrm-dev \
  libpixman-1-dev libpng-dev librsvg2-dev libsfdo-dev \
  libxcb1-dev libxcb-ewmh-dev libxcb-icccm4-dev xwayland \
  libvulkan-dev glslc scdoc gettext
```

</details>

<details>
<summary>Fedora 44+</summary>

```sh
sudo dnf install meson ninja-build pkgconf-pkg-config 'pkgconfig(wlroots-0.20)' \
  wayland-protocols-devel libxml2-devel glib2-devel cairo-devel \
  pango-devel libinput-devel libxkbcommon-devel libdrm-devel \
  pixman-devel libpng-devel librsvg2-devel libsfdo-devel \
  xorg-x11-server-Xwayland vulkan-loader-devel glslc scdoc gettext
```

</details>

### Build & Install

```sh
meson setup build --buildtype=release
meson compile -C build
sudo meson install -C build
```

Run unit tests with:

```sh
meson setup build-test -Dtest=enabled
meson compile -C build-test
meson test -C build-test --print-errorlogs
```

## Quick Start

1. Enable Vulkan rendering in your session environment (`~/.config/xeon/environment` or launch command):

   ```sh
   WLR_RENDERER=vulkan xeon
   ```

2. Enable the `fx` plugin in `~/.config/xeon/rc.xml`:

   ```xml
   <plugins enabled="yes">
     <plugin name="fx" enabled="yes">
       <option name="blur">yes</option>
       <option name="blur_passes">3</option>
       <option name="blur_offset">2.0</option>
       <option name="liquid_glass">yes</option>
       <option name="glass_mode">dark</option>
       <option name="corner_radius">12</option>
       <option name="shadows">yes</option>
       <option name="animations">yes</option>
       <option name="switcher">yes</option>
     </plugin>
   </plugins>
   ```

3. Hot-reload plugins and configuration at any time without ending your session:

   ```sh
   xeon --reconfigure
   ```

   Or bind `ReloadPlugins` in `rc.xml` to reload only plugins:

   ```xml
   <keybind key="W-S-r">
     <action name="ReloadPlugins" />
   </keybind>
   ```

## GPU Profiling

Set `XEON_FX_PROFILE=1` to emit per-second hardware GPU timestamp (`VK_QUERY_TYPE_TIMESTAMP`) and CPU frame-time breakdowns (`fps`, `drops`, `gpu_ms`, `cpu_ms`, blur pass counts, and draw counts) to `xeon`'s log output:

```sh
WLR_RENDERER=vulkan XEON_FX_PROFILE=1 xeon -V
```

## Documentation

- [Live Website & Interactive Demo](https://xunflash.github.io/xeon/)
- [Plugin System & `xeon-fx` Option Reference](docs/PLUGINS.md)
- [Changelog](CHANGELOG.md)
- [Contributing Guide](CONTRIBUTING.md)
- [Security Policy](SECURITY.md)

## Attribution & License

Xeon is forked from [labwc](https://github.com/labwc/labwc) (`0.20.3`) and builds on top of [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots). All upstream copyright notices and git history are preserved.

Licensed under the **GNU General Public License v2.0 only (`GPL-2.0-only`)**. See [LICENSE](LICENSE) for full details.
