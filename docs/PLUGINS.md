# Xeon Plugin System & `libxeon-fx` Visual Effects Plugin

Xeon extends the `labwc 0.20.3` core with a minimal, hot-reloadable shared-object plugin architecture (`include/plugin.h`, `src/plugin.c`) and a native Vulkan 1.1 compositor effects plugin (`plugins/fx/` → `libxeon-fx.so`).

## Architecture & Hot Reload

- **Minimal core surface**: Plugins receive a versioned `struct lab_plugin_host` and register callbacks in `struct lab_plugin_hooks` (output render/frame scheduling, view lifecycle/geometry, interactive move/resize, snap overlay, and window-switcher hooks).
- **Safe in-place hot reload**: Before calling `dlopen()`, `src/plugin.c` copies each `.so` into a per-generation staged path under `$XDG_RUNTIME_DIR/xeon-plugins-<pid>/`. Rebuilding a plugin on disk and triggering `xeon --reconfigure`, `SIGHUP`, or the `ReloadPlugins` action cleanly runs `fini()`, `dlclose()`, unlinks the previous staged copy, and loads the new binary without restarting your Wayland session.
- **Automatic safety fallbacks**: Session lock screens (`ext-session-lock`) and the magnifier bypass custom rendering and fall back directly to stock `wlr_scene` rendering.

### Plugin Search Order

When `<plugin name="fx" enabled="yes">` has no explicit `path` attribute, Xeon searches in order:

1. `$XEON_PLUGIN_DIR` (or `$LABWC_PLUGIN_DIR` if unset)
2. `~/.config/xeon/plugins` and `~/.local/lib/xeon/plugins`
3. `~/.config/labwc/plugins` and `~/.local/lib/labwc/plugins` (legacy fallback)
4. Installed system plugin directory (`<prefix>/<libdir>/xeon/plugins`)
5. `/usr/local/lib/xeon/plugins` and `/usr/lib/xeon/plugins`

In each directory, Xeon probes `libxeon-<name>.so`, `xeon-<name>.so`, `liblabwc-<name>.so`, `labwc-<name>.so`, and `<name>.so`.

## Configuration (`~/.config/xeon/rc.xml`)

```xml
<plugins enabled="yes">
  <plugin name="fx" enabled="yes">
    <!-- Dual Kawase frosted blur + Liquid Glass -->
    <option name="blur">yes</option>
    <option name="blur_passes">3</option>
    <option name="blur_offset">2.0</option>
    <option name="blur_windows">yes</option>
    <option name="blur_layers">yes</option>
    <option name="blur_alpha_threshold">0.04</option>
    <option name="blur_layer_exclude">wallpaper,swww-daemon,hyprpaper,mpvpaper</option>
    <option name="blur_window_exclude">chrome,chromium,firefox,brave,vivaldi,electron,code,vscode,mpv,vlc,obs,libreoffice,gimp,blender,steam</option>

    <option name="liquid_glass">yes</option>
    <option name="glass_mode">dark</option> <!-- dark | light -->
    <option name="glass_refraction">10.0</option>
    <option name="glass_dispersion">2.2</option>
    <option name="glass_specular">0.42</option>
    <option name="glass_saturation">1.18</option>
    <option name="glass_thickness">26.0</option>

    <!-- All-4-corner analytical SDF rounding + hollow Gaussian shadows -->
    <option name="corner_radius">12</option>
    <option name="round_csd">yes</option>
    <option name="round_maximized">no</option>
    <option name="shadows">yes</option>
    <option name="shadow_sigma">18.0</option>
    <option name="shadow_opacity">0.42</option>
    <option name="border_width">1.0</option>

    <!-- Spring animations (open/close/minimize/maximize/tile + drag + snap preview) -->
    <option name="animations">yes</option>
    <option name="spring_stiffness">360.0</option>
    <option name="spring_damping">30.0</option>
    <option name="open_scale">0.88</option>
    <option name="close_scale">0.88</option>
    <option name="minimize_scale">0.28</option>
    <option name="drag_animation">yes</option>
    <option name="drag_scale">1.016</option>
    <option name="drag_tilt">2.6</option>
    <option name="drag_inertia">yes</option>
    <option name="snap_preview_animation">yes</option>

    <!-- Deck Carousel Alt+Tab switcher -->
    <option name="switcher">yes</option>
    <option name="switcher_backdrop_blur">yes</option>
    <option name="switcher_backdrop_dim">0.42</option>
    <option name="switcher_card_radius">16.0</option>
  </plugin>
</plugins>
```

You can also bind a key to hot-reload plugins without reloading the rest of `rc.xml`:

```xml
<keybind key="W-S-r">
  <action name="ReloadPlugins" />
</keybind>
```

## Complete `xeon-fx` Option Reference

### Blur & Liquid Glass

| Option | Type | Default | Range / Notes |
| --- | --- | --- | --- |
| `blur` | bool | `yes` | Enable Dual Kawase frosted blur |
| `blur_passes` | int | `3` | `1`–`4` downsample/upsample pyramid levels |
| `blur_offset` | float | `2.0` | `0.5`–`5.0` Dual Kawase tap offset |
| `blur_windows` | bool | `yes` | Apply backdrop blur behind translucent windows |
| `blur_layers` | bool | `yes` | Apply alpha-masked backdrop blur behind layer-shell surfaces |
| `blur_alpha_threshold` | float | `0.04` | `0.005`–`0.5` alpha cutoff for layer-shell blur masking |
| `blur_layer_exclude` | csv | `wallpaper,swww-daemon,hyprpaper,mpvpaper` | Layer-shell namespaces excluded from blur |
| `blur_window_exclude` | csv | `chrome,chromium,firefox,brave,vivaldi,electron,code,vscode,mpv,vlc,obs,libreoffice,gimp,blender,steam` | Opaque app IDs/tokens excluded from backdrop blur |
| `liquid_glass` | bool | `yes` | Enable Liquid Glass refraction & rim shader |
| `glass_mode` | enum | `dark` | `dark` or `light` default tint/rim preset |
| `glass_refraction` | float | `10.0` | `0.0`–`32.0` edge lens displacement in pixels |
| `glass_dispersion` | float | `2.2` | `0.0`–`10.0` chromatic aberration strength |
| `glass_specular` | float | `0.42` | `0.0`–`1.5` specular rim highlight intensity |
| `glass_saturation` | float | `1.18` | `0.5`–`2.0` backdrop chroma saturation multiplier |
| `glass_thickness` | float | `26.0` | `4.0`–`80.0` optical edge rim thickness in pixels |
| `glass_tint` | `#RRGGBB[AA]` | preset | Custom glass body tint color |
| `glass_rim` | `#RRGGBB[AA]` | preset | Custom glass rim highlight color |

### Corners, Shadows & Borders

| Option | Type | Default | Range / Notes |
| --- | --- | --- | --- |
| `corner_radius` | int | `12` | `0`–`64` logical px (falls back to `<theme><cornerRadius>` if unset) |
| `round_csd` | bool | `yes` | Apply analytical corner rounding to client-side-decorated windows |
| `round_maximized` | bool | `no` | Keep rounded corners on maximized windows |
| `shadows` | bool | `yes` | Enable analytical exterior-only Gaussian drop shadows |
| `shadow_sigma` | float | `18.0` | `2.0`–`64.0` blur sigma in logical px |
| `shadow_opacity` | float | `0.42` | `0.0`–`1.0` shadow alpha |
| `border_width` | float | `1.0` | `0.0`–`6.0` crisp analytical hairline border width |

### Animations & Interaction

| Option | Type | Default | Range / Notes |
| --- | --- | --- | --- |
| `animations` | bool | `yes` | Enable spring window transitions |
| `spring_stiffness` | float | `360.0` | `60.0`–`1200.0` Hooke spring constant |
| `spring_damping` | float | `30.0` | `5.0`–`120.0` damping coefficient |
| `open_scale` | float | `0.88` | `0.3`–`1.0` initial open scale |
| `close_scale` | float | `0.88` | `0.3`–`1.0` target close ghost scale |
| `minimize_scale` | float | `0.28` | `0.05`–`0.9` target minimize scale |
| `drag_animation` | bool | `yes` | Lift/scale/tilt feedback while dragging windows |
| `drag_scale` | float | `1.016` | `1.0`–`1.08` drag lift scale |
| `drag_tilt` | float | `2.6` | `0.0`–`10.0` maximum drag velocity tilt in degrees |
| `drag_inertia` | bool | `yes` | Smooth spring settle on release and unsnap morphing |
| `snap_preview_animation` | bool | `yes` | Animated glass overlay when dragging to screen snap edges |
| `snap_preview_tint` | `#RRGGBB[AA]` | `#3d8af538` | Snap preview fill color |
| `snap_preview_rim` | `#RRGGBB[AA]` | `#9ed4ffb8` | Snap preview rim color |

### Deck Carousel Window Switcher

| Option | Type | Default | Range / Notes |
| --- | --- | --- | --- |
| `switcher` | bool | `yes` | Replace the stock Alt+Tab OSD with the GPU Deck Carousel |
| `switcher_backdrop_blur` | bool | `yes` | Blur desktop backdrop while switcher is active |
| `switcher_backdrop_dim` | float | `0.42` | `0.0`–`0.9` backdrop dim opacity |
| `switcher_card_radius` | float | `16.0` | `0.0`–`40.0` switcher preview card corner radius |
| `switcher_accent` | `#RRGGBB[AA]` | `#85c7ffe0` | Focused card highlight border color |

## Runtime Requirements & Profiling

- `libxeon-fx.so` requires `WLR_RENDERER=vulkan` and shares wlroots' Vulkan device for zero-copy DMA-BUF presentation.
- If wlroots is not running on the Vulkan renderer (e.g. GLES2 or Pixman), `libxeon-fx.so` logs an error and cleanly declines initialization while `xeon` continues with stock `wlr_scene` rendering.
- Set `XEON_FX_PROFILE=1` to log per-second hardware GPU timestamp (`VK_QUERY_TYPE_TIMESTAMP`) and CPU frame timings.

## Writing a Custom Plugin

Export `lab_plugin_get_descriptor` matching `LAB_PLUGIN_API_VERSION` from `include/plugin.h`:

```c
#include "plugin.h"

static void *
my_init(const struct lab_plugin_host *host,
		const struct lab_plugin_config *cfg,
		struct lab_plugin_hooks *hooks)
{
	/* Populate any subset of hooks and return opaque plugin state */
	return state;
}

static void
my_fini(void *data)
{
	/* Release all GPU/CPU resources cleanly before dlclose() */
}

static const struct lab_plugin_descriptor desc = {
	.api_version = LAB_PLUGIN_API_VERSION,
	.name = "my-plugin",
	.version = "0.1.0",
	.init = my_init,
	.fini = my_fini,
};

const struct lab_plugin_descriptor *
lab_plugin_get_descriptor(void)
{
	return &desc;
}
```

## Shell Compatibility

- Translucent layer-shell surfaces (Waybar, Quickshell, SwayNC, Fuzzel, Mako, etc.) use surface-alpha-masked blur so floating bars, docks, and popups only blur within their actual non-transparent pixels.
- All standard Wayland protocols (`wlr-layer-shell`, `ext-foreign-toplevel`, `wlr-foreign-toplevel`, `ext-workspace`, `wlr-screencopy`, `ext-session-lock`, XWayland) remain untouched in core.
