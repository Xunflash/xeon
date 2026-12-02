# Changelog

All notable changes to Xeon are documented in this file.

## [0.1.0] - Initial Public Release

Forked from [labwc 0.20.3](https://github.com/labwc/labwc/releases/tag/0.20.3) (`e0a3970`).

### Added
- **Hot-reloadable C plugin system** (`include/plugin.h`, `src/plugin.c`):
  - Versioned plugin ABI (`LAB_PLUGIN_API_VERSION`) with output render, view lifecycle/geometry, interactive move/resize, snap overlay, and window-switcher hooks.
  - Per-generation `.so` staging under `$XDG_RUNTIME_DIR/xeon-plugins-<pid>/` enabling safe rebuild-and-reload via `xeon --reconfigure`, `SIGHUP`, or `<action name="ReloadPlugins" />`.
- **Native Vulkan 1.1 visual effects plugin** (`plugins/fx/` → `libxeon-fx.so`):
  - Zero-blit direct-to-swapchain Vulkan rendering sharing wlroots' `VkDevice` / `VkQueue`.
  - Dual Kawase frosted blur with surface-alpha-masked layer-shell support and dirty-rect blur reuse.
  - Liquid Glass optical refraction, chromatic dispersion, specular rim lighting, and saturation enhancement.
  - All-4-corner analytical SDF rounding (SSD + CSD) and exterior-only hollow Gaussian drop shadows.
  - 120 Hz critically damped spring animations for open/close (with async close ghosts), minimize/unminimize, maximize/tile/drag-away unsnap morphing, drag lift/tilt/inertia, crisp 1:1 edge resizing, and glass snap-zone previews.
  - Deck Carousel Alt+Tab window switcher with live thumbnails, backdrop blur/dimming, and pointer selection.
  - Multi-window opaque occlusion culling, pinned buffer lifetime management across frames in flight, and `XEON_FX_PROFILE=1` hardware GPU timestamp profiling.
- **Xeon branding & session integration**:
  - Dedicated `xeon` executable, `libxeon-fx.so` plugin, `~/.config/xeon` configuration directory (with automatic fallback to `~/.config/labwc`), `xeon.desktop`, `xeon-portals.conf`, `xeon-session.target`, original SVG icons, and `xeon(1)` manpage.
