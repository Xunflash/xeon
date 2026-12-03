<div align="center">

<img src="data/xeon.svg" alt="Xeon logo" width="92" height="92" />

# Xeon

**A Vulkan-accelerated Wayland stacking compositor with hot-reloadable visual effects.**

[![Website](https://img.shields.io/badge/Website-xunflash.github.io%2Fxeon-38bdf8.svg)](https://xunflash.github.io/xeon/)
[![CI](https://github.com/Xunflash/xeon/actions/workflows/ci.yml/badge.svg)](https://github.com/Xunflash/xeon/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Xunflash/xeon?color=6366f1)](https://github.com/Xunflash/xeon/releases/latest)
[![License: GPL-2.0-only](https://img.shields.io/badge/License-GPL--2.0--only-blue.svg)](LICENSE)

**[Live Interactive Demo](https://xunflash.github.io/xeon/)** · **[Download Releases](https://github.com/Xunflash/xeon/releases/latest)** · **[Plugin Reference](docs/PLUGINS.md)**

</div>

---

**Xeon** is a lightweight, Openbox-inspired Wayland stacking compositor built on `wlroots 0.20` and forked from `labwc 0.20.3`. It keeps `labwc`'s clean XML configuration and Wayland protocol stack intact while adding a hot-reloadable C plugin ABI and a native Vulkan 1.1 visual effects plugin (`libxeon-fx.so`) designed for crisp, high-refresh-rate desktops.

## Features

| Area | What Xeon Adds |
| --- | --- |
| **Blur & Liquid Glass** | Multi-pass Dual Kawase frosted blur, optical edge refraction, chromatic dispersion, specular rim lighting, and alpha-masked layer-shell blur for floating bars and docks. |
| **Corners & Shadows** | Anti-aliased analytical SDF rounding on all 4 corners (SSD + CSD) and exterior-only hollow Gaussian drop shadows without interior overdraw. |
| **120 Hz Spring Physics** | Critically damped spring animations for open/close ghosts, minimize, maximize/tile/unsnap morphing, interactive drag lift & tilt inertia, crisp 1:1 edge resizing, and snap previews. |
| **Deck Carousel Alt+Tab** | Hardware-accelerated live-thumbnail window switcher with frosted backdrop dimming and pointer selection. |
| **Zero-Blit Vulkan Pipeline** | Shares wlroots' `VkDevice` for direct-to-swapchain DMA-BUF presentation, dirty-rect blur reuse, opaque occlusion culling, and `VK_QUERY_TYPE_TIMESTAMP` GPU profiling. |
| **Hot-Reloadable Plugins** | Per-generation `.so` staging under `$XDG_RUNTIME_DIR` lets you rebuild and reload plugins live via `xeon --reconfigure` or `SIGHUP`, with automatic fallback on lock screens or non-Vulkan backends. |
| **`labwc` Compatibility** | Reads `~/.config/xeon/rc.xml` with automatic fallback to `~/.config/labwc/rc.xml`, and installs side-by-side with `labwc` with zero file conflicts. |

## Installation

### Option 1: Prebuilt Packages (Recommended)

Native packages (including `xeon`, `libxeon-fx.so`, session files, icons, and `man xeon`) are built automatically for `x86_64` and `ARM64` on every [GitHub Release](https://github.com/Xunflash/xeon/releases/latest).

1. Download the package matching your distro and CPU architecture from [Releases](https://github.com/Xunflash/xeon/releases/latest) (plus `SHA256SUMS.txt` if you want to verify integrity):

   ```sh
   # Optional: verify checksum after downloading
   sha256sum --ignore-missing -c SHA256SUMS.txt
   ```

2. Install using your distribution's package manager:

   - **Ubuntu 26.04 LTS** (`amd64` / `arm64`, bundles private `libwlroots-0.20` — no PPA required):
     ```sh
     sudo apt install ./xeon_*_ubuntu26.04_*.deb
     ```
   - **Debian Testing** (`amd64` / `arm64`):
     ```sh
     sudo apt install ./xeon_*_debian-testing_*.deb
     ```
   - **Fedora 44** (`x86_64` / `aarch64`):
     ```sh
     sudo dnf install ./xeon-*.fc44.*.rpm
     ```
   - **Arch Linux** (`x86_64`):
     ```sh
     sudo pacman -U ./xeon-*-x86_64.pkg.tar.zst
     ```

Local packaging recipes (`build-deb.sh`, `xeon.spec`, `PKGBUILD`) are also available in [`packaging/`](packaging/).

### Option 2: Build from Source

Xeon requires `wlroots 0.20` plus standard `labwc` dependencies. To build `libxeon-fx.so`, also install Vulkan headers (`libvulkan-dev` / `vulkan-headers`) and `glslc` (`shaderc`).

<details>
<summary>Install build dependencies (Arch / Debian &amp; Ubuntu / Fedora)</summary>

**Arch Linux:**
```sh
sudo pacman -S --needed base-devel meson ninja pkgconf wlroots0.20 \
  wayland-protocols libxml2 glib2 cairo pango libinput libxkbcommon \
  libdrm pixman libpng librsvg libsfdo xorg-xwayland \
  vulkan-headers vulkan-icd-loader shaderc scdoc
```

**Debian Testing / Ubuntu 26.04+:**
```sh
sudo apt install meson ninja-build pkgconf libwlroots-0.20-dev \
  wayland-protocols libxml2-dev libglib2.0-dev libcairo2-dev \
  libpango1.0-dev libinput-dev libxkbcommon-dev libdrm-dev \
  libpixman-1-dev libpng-dev librsvg2-dev libsfdo-dev \
  libxcb1-dev libxcb-ewmh-dev libxcb-icccm4-dev xwayland \
  libvulkan-dev glslc scdoc gettext
```

**Fedora 44+:**
```sh
sudo dnf install meson ninja-build pkgconf-pkg-config 'pkgconfig(wlroots-0.20)' \
  wayland-protocols-devel libxml2-devel glib2-devel cairo-devel \
  pango-devel libinput-devel libxkbcommon-devel libdrm-devel \
  pixman-devel libpng-devel librsvg2-devel libsfdo-devel \
  xorg-x11-server-Xwayland vulkan-loader-devel glslc scdoc gettext
```

</details>

Compile and install with Meson:

```sh
git clone https://github.com/Xunflash/xeon.git
cd xeon
meson setup build --buildtype=release
meson compile -C build
sudo meson install -C build
```

<details>
<summary>Run unit tests</summary>

```sh
meson setup build-test -Dtest=enabled
meson compile -C build-test
meson test -C build-test --print-errorlogs
```

</details>

## Getting Started

### 1. Enable the Vulkan Effects Plugin

Create `~/.config/xeon/rc.xml` (if you already use `labwc`, Xeon automatically falls back to `~/.config/labwc/rc.xml` when `~/.config/xeon/` doesn't exist):

```xml
<?xml version="1.0"?>
<labwc_config>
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
</labwc_config>
```

See [docs/PLUGINS.md](docs/PLUGINS.md) for the complete list of blur, Liquid Glass, shadow, spring animation, and switcher options.

### 2. Enable Vulkan & Launch Xeon

`libxeon-fx.so` requires wlroots' Vulkan renderer (`WLR_RENDERER=vulkan`). Without it, Xeon runs cleanly with stock `wlr_scene` rendering.

- **Display Manager (SDDM / GDM / LightDM / greetd):**
  Add `WLR_RENDERER=vulkan` to `~/.config/xeon/environment`:
  ```sh
  mkdir -p ~/.config/xeon
  echo 'WLR_RENDERER=vulkan' >> ~/.config/xeon/environment
  ```
  Then choose **Xeon** on your login screen.

- **From a TTY (or nested inside an existing Wayland desktop to try it safely):**
  ```sh
  WLR_RENDERER=vulkan xeon
  ```

### 3. Hot-Reload & GPU Profiling

Reload configuration and recompiled plugins live without ending your session:

```sh
xeon --reconfigure
```

Or bind a shortcut in `rc.xml` to hot-reload plugins only:

```xml
<keybind key="W-S-r">
  <action name="ReloadPlugins" />
</keybind>
```

To inspect per-second Vulkan hardware GPU timestamps (`VK_QUERY_TYPE_TIMESTAMP`) and CPU frame times:

```sh
WLR_RENDERER=vulkan XEON_FX_PROFILE=1 xeon -V
```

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

## Documentation

- [Interactive Website](https://xunflash.github.io/xeon/)
- [Plugin System & `xeon-fx` Option Reference](docs/PLUGINS.md)
- [Changelog](CHANGELOG.md)
- [Contributing Guide](CONTRIBUTING.md)
- [Security Policy](SECURITY.md)

## Credits & License

Xeon is forked from [labwc](https://github.com/labwc/labwc) (`0.20.3`) and built on [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots), preserving upstream git history and copyright notices. It is maintained independently on a best-effort basis — please file Xeon-related issues in [this repository](https://github.com/Xunflash/xeon/issues) rather than upstream `labwc`.

Licensed under **GNU General Public License v2.0 only (`GPL-2.0-only`)**. See [LICENSE](LICENSE).
